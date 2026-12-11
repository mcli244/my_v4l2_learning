// SPDX-License-Identifier: GPL-2.0
/*
 * my_simvideo — 独立虚拟视频采集驱动（采集层）
 *
 * 通过设备树 + v4l2-async 异步框架与 my_sim_sensor.ko 绑定，两个模块无代码依赖，
 * 加载顺序任意。
 *
 * 对应设备树示例:
 *   sim_capture: sim-capture {
 *       compatible = "up3d,sim-capture";
 *       status = "okay";
 *       port {
 *           sim_capture_in: endpoint {
 *               remote-endpoint = <&sim_sensor_out>;
 *           };
 *       };
 *   sim_capture: sim-capture {
 *       compatible = "up3d,sim-capture";
 *       status = "okay";
 *       port {
 *           sim_capture_in: endpoint {
 *               remote-endpoint = <&sim_sensor_out>;
 *           };
 *       };
 *   };
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/timer.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/platform_device.h>
#include <linux/videodev2.h>

#include <media/media-device.h>
#include <media/media-entity.h>
#include <media/v4l2-async.h>
#include <media/v4l2-device.h>
#include <media/v4l2-dev.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-fh.h>
#include <media/v4l2-subdev.h>
#include <media/videobuf2-v4l2.h>
#include <media/videobuf2-vmalloc.h>

#define DRV_NAME		"my-simvideo"
#define SIM_FRAME_MS		30
#define SIM_SENSOR_PAD_SOURCE	0

#ifndef SIM_DEBUG
#define SIM_DEBUG		0
#endif

#if SIM_DEBUG
#define sim_dbg(dev, fmt, ...)	dev_info((dev), "[%s] " fmt, __func__, ##__VA_ARGS__)
#else
#define sim_dbg(dev, fmt, ...)	do { } while (0)
#endif

struct sim_cap_fmt {
	u32 pixelformat;
	u32 width;
	u32 height;
	u32 mbus_code;
	u32 bpp;
};

static const struct sim_cap_fmt sim_cap_fmts[] = {
	{ V4L2_PIX_FMT_GREY,    640, 480, MEDIA_BUS_FMT_Y8_1X8,       1 },
	{ V4L2_PIX_FMT_GREY,    320, 240, MEDIA_BUS_FMT_Y8_1X8,       1 },
	{ V4L2_PIX_FMT_YUYV,    640, 480, MEDIA_BUS_FMT_YUYV8_1X16,   2 },
	{ V4L2_PIX_FMT_RGB24,   640, 480, MEDIA_BUS_FMT_RGB888_1X24,  3 },
	{ V4L2_PIX_FMT_SRGGB10, 832, 608, MEDIA_BUS_FMT_SRGGB10_1X10, 2 },
};

struct sim_dev {
	struct device *dev;

	struct media_device mdev;
	struct v4l2_device v4l2_dev;
	struct video_device vdev;
	struct media_pad vdev_pad;		/* 采集节点 SINK */

	/* v4l2-async: 等待并绑定远端 sensor subdev */
	struct v4l2_async_notifier notifier;
	struct v4l2_subdev *sensor_sd;
	bool media_registered;

	const struct sim_cap_fmt *cur_cap;
	struct v4l2_format cur_fmt;

	struct vb2_info {
		struct vb2_queue queue;
		struct mutex lock;
		struct list_head buf_list;
		spinlock_t buf_lock;
		struct timer_list timer;
		u32 sequence;
		bool streaming;
	} vb2_info;
};

struct sim_buffer {
	struct vb2_v4l2_buffer vb;
	struct list_head list;
};

static inline struct sim_dev *vb2_to_sim(struct vb2_queue *q)
{
	return container_of(q, struct sim_dev, vb2_info.queue);
}

static inline struct sim_dev *notifier_to_sim(struct v4l2_async_notifier *n)
{
	return container_of(n, struct sim_dev, notifier);
}

static inline struct sim_buffer *to_sim_buffer(struct vb2_buffer *vb)
{
	return container_of(to_vb2_v4l2_buffer(vb), struct sim_buffer, vb);
}

/* ---------- 格式辅助与 sensor 协商 ---------- */

static bool sim_pixfmt_first_seen(unsigned int i)
{
	unsigned int j;

	for (j = 0; j < i; j++)
		if (sim_cap_fmts[j].pixelformat == sim_cap_fmts[i].pixelformat)
			return false;
	return true;
}

static const struct sim_cap_fmt *sim_find_cap_fmt(u32 pixfmt, u32 w, u32 h)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(sim_cap_fmts); i++) {
		const struct sim_cap_fmt *cf = &sim_cap_fmts[i];

		if (cf->pixelformat == pixfmt && cf->width == w && cf->height == h)
			return cf;
	}
	return NULL;
}

static void sim_fill_cap_fmt(struct v4l2_format *f, const struct sim_cap_fmt *cf)
{
	memset(&f->fmt.pix, 0, sizeof(f->fmt.pix));
	f->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	f->fmt.pix.width = cf->width;
	f->fmt.pix.height = cf->height;
	f->fmt.pix.pixelformat = cf->pixelformat;
	f->fmt.pix.field = V4L2_FIELD_NONE;
	f->fmt.pix.bytesperline = cf->width * cf->bpp;
	f->fmt.pix.sizeimage = cf->width * cf->height * cf->bpp;
	f->fmt.pix.colorspace = V4L2_COLORSPACE_SRGB;
}

static bool sim_sensor_can_output(struct sim_dev *sim, u32 code, u32 w, u32 h)
{
	struct v4l2_subdev_frame_size_enum fse = {
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
		.pad = SIM_SENSOR_PAD_SOURCE,
		.code = code,
	};

	if (!sim->sensor_sd)
		return false;

	for (fse.index = 0; ; fse.index++) {
		if (v4l2_subdev_call(sim->sensor_sd, pad, enum_frame_size, NULL, &fse))
			return false;
		if (fse.min_width == w && fse.max_width == w &&
		    fse.min_height == h && fse.max_height == h)
			return true;
	}
}

static int sim_negotiate_sensor(struct sim_dev *sim, const struct sim_cap_fmt *cf)
{
	struct v4l2_subdev_format sfmt = {
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
		.pad = SIM_SENSOR_PAD_SOURCE,
	};
	int ret;

	if (!sim->sensor_sd)
		return -ENODEV;

	sfmt.format.width = cf->width;
	sfmt.format.height = cf->height;
	sfmt.format.code = cf->mbus_code;
	sfmt.format.field = V4L2_FIELD_NONE;

	ret = v4l2_subdev_call(sim->sensor_sd, pad, set_fmt, NULL, &sfmt);
	if (ret)
		return ret;

	if (sfmt.format.code != cf->mbus_code ||
	    sfmt.format.width != cf->width ||
	    sfmt.format.height != cf->height)
		return -EINVAL;

	return 0;
}

/* ---------- v4l2 fops / ioctl ---------- */

static const struct v4l2_file_operations sim_fops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.unlocked_ioctl = video_ioctl2,
	.mmap = vb2_fop_mmap,
	.poll = vb2_fop_poll,
};

static int sim_querycap(struct file *file, void *fh, struct v4l2_capability *cap)
{
	strscpy(cap->driver, DRV_NAME, sizeof(cap->driver));
	strscpy(cap->card, "V4L2 Demo Device", sizeof(cap->card));
	strscpy(cap->bus_info, "platform:" DRV_NAME, sizeof(cap->bus_info));
	return 0;
}

static int sim_enum_fmt_vid_cap(struct file *file, void *fh, struct v4l2_fmtdesc *f)
{
	unsigned int i, n = 0;

	for (i = 0; i < ARRAY_SIZE(sim_cap_fmts); i++) {
		if (!sim_pixfmt_first_seen(i))
			continue;
		if (n++ == f->index) {
			f->pixelformat = sim_cap_fmts[i].pixelformat;
			return 0;
		}
	}
	return -EINVAL;
}

static int sim_g_fmt_vid_cap(struct file *file, void *fh, struct v4l2_format *f)
{
	struct sim_dev *sim = video_drvdata(file);

	memcpy(f, &sim->cur_fmt, sizeof(*f));
	return 0;
}

static int sim_match_fmt(struct sim_dev *sim, struct v4l2_format *f,
			 const struct sim_cap_fmt **out)
{
	const struct sim_cap_fmt *cf;

	if (f->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;

	if (f->fmt.pix.field != V4L2_FIELD_ANY && f->fmt.pix.field != V4L2_FIELD_NONE)
		return -EINVAL;

	cf = sim_find_cap_fmt(f->fmt.pix.pixelformat, f->fmt.pix.width, f->fmt.pix.height);
	if (!cf)
		return -EINVAL;

	if (!sim_sensor_can_output(sim, cf->mbus_code, cf->width, cf->height))
		return -EINVAL;

	*out = cf;
	return 0;
}

static int sim_try_fmt_vid_cap(struct file *file, void *fh, struct v4l2_format *f)
{
	struct sim_dev *sim = video_drvdata(file);
	const struct sim_cap_fmt *cf;
	int ret;

	ret = sim_match_fmt(sim, f, &cf);
	if (ret)
		return ret;

	sim_fill_cap_fmt(f, cf);
	return 0;
}

static int sim_s_fmt_vid_cap(struct file *file, void *fh, struct v4l2_format *f)
{
	struct sim_dev *sim = video_drvdata(file);
	const struct sim_cap_fmt *cf;
	int ret;

	if (vb2_is_busy(&sim->vb2_info.queue))
		return -EBUSY;

	ret = sim_match_fmt(sim, f, &cf);
	if (ret)
		return ret;

	ret = sim_negotiate_sensor(sim, cf);
	if (ret)
		return ret;

	sim_fill_cap_fmt(f, cf);
	sim->cur_cap = cf;
	memcpy(&sim->cur_fmt, f, sizeof(*f));
	return 0;
}

static const struct v4l2_ioctl_ops sim_ioctl_ops = {
	.vidioc_querycap = sim_querycap,
	.vidioc_enum_fmt_vid_cap = sim_enum_fmt_vid_cap,
	.vidioc_g_fmt_vid_cap = sim_g_fmt_vid_cap,
	.vidioc_s_fmt_vid_cap = sim_s_fmt_vid_cap,
	.vidioc_try_fmt_vid_cap = sim_try_fmt_vid_cap,

	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
};

/* ---------- vb2 回调 ---------- */

static int sim_vb2_queue_setup(struct vb2_queue *q,
			       unsigned int *num_buffers,
			       unsigned int *num_planes,
			       unsigned int sizes[],
			       struct device *alloc_devs[])
{
	struct sim_dev *sim = vb2_to_sim(q);

	if (*num_planes)
		return sizes[0] < sim->cur_fmt.fmt.pix.sizeimage ? -EINVAL : 0;

	*num_planes = 1;
	sizes[0] = sim->cur_fmt.fmt.pix.sizeimage;
	if (*num_buffers < 2)
		*num_buffers = 2;
	return 0;
}

static int sim_vb2_buf_prepare(struct vb2_buffer *vb)
{
	struct sim_dev *sim = vb2_to_sim(vb->vb2_queue);
	unsigned long size = sim->cur_fmt.fmt.pix.sizeimage;

	if (vb2_plane_size(vb, 0) < size)
		return -EINVAL;

	vb2_set_plane_payload(vb, 0, size);
	return 0;
}

static void sim_vb2_buf_queue(struct vb2_buffer *vb)
{
	struct sim_dev *sim = vb2_to_sim(vb->vb2_queue);
	struct sim_buffer *buf = to_sim_buffer(vb);
	unsigned long flags;

	spin_lock_irqsave(&sim->vb2_info.buf_lock, flags);
	list_add_tail(&buf->list, &sim->vb2_info.buf_list);
	spin_unlock_irqrestore(&sim->vb2_info.buf_lock, flags);
}

static void fill_frame(u8 *vaddr, u32 size)
{
	u32 i;

	for (i = 0; i < size; i++)
		vaddr[i] = i & 0xff;
}

static void sim_fill_frame(struct sim_dev *sim, struct sim_buffer *buf)
{
	u8 *vaddr = vb2_plane_vaddr(&buf->vb.vb2_buf, 0);

	if (vaddr)
		fill_frame(vaddr, sim->cur_fmt.fmt.pix.sizeimage);

	buf->vb.vb2_buf.timestamp = ktime_get_ns();
	buf->vb.sequence = sim->vb2_info.sequence++;
	vb2_buffer_done(&buf->vb.vb2_buf, VB2_BUF_STATE_DONE);
}

static void sim_vb2_timer_func(struct timer_list *t)
{
	struct sim_dev *sim = from_timer(sim, t, vb2_info.timer);
	struct sim_buffer *buf = NULL;
	unsigned long flags;

	spin_lock_irqsave(&sim->vb2_info.buf_lock, flags);
	if (!list_empty(&sim->vb2_info.buf_list)) {
		buf = list_first_entry(&sim->vb2_info.buf_list, struct sim_buffer, list);
		list_del_init(&buf->list);
	}
	spin_unlock_irqrestore(&sim->vb2_info.buf_lock, flags);

	if (buf)
		sim_fill_frame(sim, buf);

	if (sim->vb2_info.streaming)
		mod_timer(&sim->vb2_info.timer, jiffies + msecs_to_jiffies(SIM_FRAME_MS));
}

static void sim_return_bufs(struct sim_dev *sim, enum vb2_buffer_state state)
{
	struct sim_buffer *buf, *tmp;
	unsigned long flags;
	LIST_HEAD(done_list);

	spin_lock_irqsave(&sim->vb2_info.buf_lock, flags);
	list_splice_init(&sim->vb2_info.buf_list, &done_list);
	spin_unlock_irqrestore(&sim->vb2_info.buf_lock, flags);

	list_for_each_entry_safe(buf, tmp, &done_list, list) {
		list_del_init(&buf->list);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}
}

static int sim_vb2_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct sim_dev *sim = vb2_to_sim(q);
	int ret;

	if (!sim->sensor_sd) {
		sim_return_bufs(sim, VB2_BUF_STATE_QUEUED);
		return -ENODEV;
	}

	ret = v4l2_subdev_call(sim->sensor_sd, video, s_stream, 1);
	if (ret) {
		sim_return_bufs(sim, VB2_BUF_STATE_QUEUED);
		return ret;
	}

	sim->vb2_info.sequence = 0;
	sim->vb2_info.streaming = true;
	mod_timer(&sim->vb2_info.timer, jiffies + msecs_to_jiffies(SIM_FRAME_MS));
	return 0;
}

static void sim_vb2_stop_streaming(struct vb2_queue *q)
{
	struct sim_dev *sim = vb2_to_sim(q);

	sim->vb2_info.streaming = false;
	del_timer_sync(&sim->vb2_info.timer);

	if (sim->sensor_sd)
		v4l2_subdev_call(sim->sensor_sd, video, s_stream, 0);

	sim_return_bufs(sim, VB2_BUF_STATE_ERROR);
}

static const struct vb2_ops sim_vb2_ops = {
	.queue_setup = sim_vb2_queue_setup,
	.buf_prepare = sim_vb2_buf_prepare,
	.buf_queue = sim_vb2_buf_queue,
	.start_streaming = sim_vb2_start_streaming,
	.stop_streaming = sim_vb2_stop_streaming,
};

static int sim_vb2_queue_init(struct sim_dev *sim)
{
	struct vb2_queue *q = &sim->vb2_info.queue;

	mutex_init(&sim->vb2_info.lock);
	spin_lock_init(&sim->vb2_info.buf_lock);
	INIT_LIST_HEAD(&sim->vb2_info.buf_list);
	timer_setup(&sim->vb2_info.timer, sim_vb2_timer_func, 0);

	q->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	q->io_modes = VB2_MMAP | VB2_USERPTR | VB2_DMABUF;
	q->drv_priv = sim;
	q->buf_struct_size = sizeof(struct sim_buffer);
	q->ops = &sim_vb2_ops;
	q->mem_ops = &vb2_vmalloc_memops;
	q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	q->lock = &sim->vb2_info.lock;
	q->dev = sim->dev;

	return vb2_queue_init(q);
}

/* ---------- v4l2-async 异步绑定回调 ---------- */

/* sensor 匹配成功时触发: 只保存 subdev 句柄（vdev 尚未注册，media link 放到 complete 里建） */
static int sim_async_bound(struct v4l2_async_notifier *notifier,
			   struct v4l2_subdev *subdev,
			   struct v4l2_async_connection *asc)
{
	struct sim_dev *sim = notifier_to_sim(notifier);

	sim->sensor_sd = subdev;
	dev_info(sim->dev, "bound sensor subdev: %s\n", subdev->name);
	return 0;
}

/* 所有 subdev 绑定完成后触发: 协商默认格式、注册 video 节点、再建立 media link */
static int sim_async_complete(struct v4l2_async_notifier *notifier)
{
	struct sim_dev *sim = notifier_to_sim(notifier);
	int ret;

	sim->cur_cap = &sim_cap_fmts[0];
	sim_fill_cap_fmt(&sim->cur_fmt, sim->cur_cap);
	ret = sim_negotiate_sensor(sim, sim->cur_cap);
	if (ret)
		return ret;

	ret = video_register_device(&sim->vdev, VFL_TYPE_VIDEO, -1);
	if (ret)
		return ret;

	/* video_register_device() 之后 vdev.entity 才挂到 mdev 上，此时才能建 link */
	ret = media_create_pad_link(&sim->sensor_sd->entity, SIM_SENSOR_PAD_SOURCE,
				    &sim->vdev.entity, 0,
				    MEDIA_LNK_FL_ENABLED | MEDIA_LNK_FL_IMMUTABLE);
	if (ret)
		goto err_video;

	ret = v4l2_device_register_subdev_nodes(&sim->v4l2_dev);
	if (ret)
		goto err_video;

	ret = media_device_register(&sim->mdev);
	if (ret)
		goto err_video;

	sim->media_registered = true;
	dev_info(sim->dev, "ready: /dev/video%d linked with %s\n",
		 sim->vdev.num, sim->sensor_sd->name);
	return 0;

err_video:
	video_unregister_device(&sim->vdev);
	return ret;
}

/* sensor 卸载时触发: 下线视频节点与媒体设备 */
static void sim_async_unbind(struct v4l2_async_notifier *notifier,
			     struct v4l2_subdev *subdev,
			     struct v4l2_async_connection *asc)
{
	struct sim_dev *sim = notifier_to_sim(notifier);

	if (sim->media_registered) {
		media_device_unregister(&sim->mdev);
		sim->media_registered = false;
	}
	video_unregister_device(&sim->vdev);
	sim->sensor_sd = NULL;
	dev_info(sim->dev, "unbound sensor subdev: %s\n", subdev->name);
}

static const struct v4l2_async_notifier_operations sim_async_ops = {
	.bound = sim_async_bound,
	.complete = sim_async_complete,
	.unbind = sim_async_unbind,
};

/* ---------- platform 驱动 probe / remove ---------- */

static int sim_probe(struct platform_device *pdev)
{
	struct sim_dev *sim;
	struct video_device *vdev;
	struct fwnode_handle *ep;
	struct v4l2_async_connection *asc;
	int ret;

	dev_info(&pdev->dev, "probe\n");

	sim = devm_kzalloc(&pdev->dev, sizeof(*sim), GFP_KERNEL);
	if (!sim)
		return -ENOMEM;

	sim->dev = &pdev->dev;
	platform_set_drvdata(pdev, sim);

	/* 1. media 设备 */
	strscpy(sim->mdev.model, DRV_NAME, sizeof(sim->mdev.model));
	strscpy(sim->mdev.bus_info, "platform:" DRV_NAME, sizeof(sim->mdev.bus_info));
	sim->mdev.dev = sim->dev;
	media_device_init(&sim->mdev);

	/* 2. v4l2 设备 */
	sim->v4l2_dev.mdev = &sim->mdev;
	ret = v4l2_device_register(sim->dev, &sim->v4l2_dev);
	if (ret)
		goto err_mdev;

	/* 3. vb2 队列 */
	ret = sim_vb2_queue_init(sim);
	if (ret)
		goto err_v4l2;

	/* 4. 初始化 video_device 与 SINK pad（真正注册放到 async complete） */
	vdev = &sim->vdev;
	strscpy(vdev->name, "my-simvideo-capture", sizeof(vdev->name));
	vdev->v4l2_dev = &sim->v4l2_dev;
	vdev->fops = &sim_fops;
	vdev->ioctl_ops = &sim_ioctl_ops;
	vdev->release = video_device_release_empty;
	vdev->device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
	vdev->queue = &sim->vb2_info.queue;
	vdev->vfl_dir = VFL_DIR_RX;
	video_set_drvdata(vdev, sim);

	vdev->entity.function = MEDIA_ENT_F_IO_V4L;
	sim->vdev_pad.flags = MEDIA_PAD_FL_SINK;
	ret = media_entity_pads_init(&vdev->entity, 1, &sim->vdev_pad);
	if (ret)
		goto err_vb2;

	/* 5. 解析设备树 endpoint，注册 v4l2-async 通知器等待 sensor */
	ep = fwnode_graph_get_next_endpoint(dev_fwnode(sim->dev), NULL);
	if (!ep) {
		dev_err(sim->dev, "no endpoint found in device tree\n");
		ret = -ENODEV;
		goto err_vdev_entity;
	}

	v4l2_async_nf_init(&sim->notifier, &sim->v4l2_dev);
	asc = v4l2_async_nf_add_fwnode_remote(&sim->notifier, ep,
					      struct v4l2_async_connection);
	fwnode_handle_put(ep);
	if (IS_ERR(asc)) {
		ret = PTR_ERR(asc);
		goto err_nf_cleanup;
	}

	sim->notifier.ops = &sim_async_ops;
	ret = v4l2_async_nf_register(&sim->notifier);
	if (ret)
		goto err_nf_cleanup;

	return 0;

err_nf_cleanup:
	v4l2_async_nf_cleanup(&sim->notifier);
err_vdev_entity:
	media_entity_cleanup(&vdev->entity);
err_vb2:
	vb2_queue_release(&sim->vb2_info.queue);
err_v4l2:
	v4l2_device_unregister(&sim->v4l2_dev);
err_mdev:
	media_device_cleanup(&sim->mdev);
	return ret;
}

static void sim_remove(struct platform_device *pdev)
{
	struct sim_dev *sim = platform_get_drvdata(pdev);

	v4l2_async_nf_unregister(&sim->notifier);
	v4l2_async_nf_cleanup(&sim->notifier);
	media_entity_cleanup(&sim->vdev.entity);
	vb2_queue_release(&sim->vb2_info.queue);
	v4l2_device_unregister(&sim->v4l2_dev);
	media_device_cleanup(&sim->mdev);
	dev_info(&pdev->dev, "remove done\n");
}

static const struct of_device_id sim_of_match[] = {
	{ .compatible = "up3d,sim-capture" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, sim_of_match);

static struct platform_driver sim_driver = {
	.probe = sim_probe,
	.remove = sim_remove,
	.driver = {
		.name = DRV_NAME,
		.of_match_table = sim_of_match,
	},
};

module_platform_driver(sim_driver);

MODULE_AUTHOR("UP3D");
MODULE_DESCRIPTION("Virtual V4L2 capture driver (v4l2-async linked to sensor)");
MODULE_LICENSE("GPL");
