#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/timer.h>

#include <media/v4l2-device.h>
#include <media/v4l2-dev.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-fh.h>
#include <linux/videodev2.h>
#include <linux/mutex.h>
#include <media/videobuf2-vmalloc.h>
#include <media/videobuf2-dma-contig.h>

#define DRV_NAME		"my-simvideo"

/* 1: enable debug logs; 0: compile out */
#ifndef SIM_DEBUG
#define SIM_DEBUG		0
#endif

#if SIM_DEBUG
#define sim_dbg(dev, fmt, ...)	dev_info((dev), "[%s] " fmt, __func__, ##__VA_ARGS__)
#else
#define sim_dbg(dev, fmt, ...)	do { } while (0)
#endif

static struct platform_device *sim_pdev;

struct sim_dev {
	struct device *dev;
	struct video_device vdev;
	struct v4l2_device v4l2_dev;
	struct v4l2_format cur_fmt;
	const struct v4l2_format *fmt_lists;
	int fmt_lists_cnt;

	struct vb2_info{
		struct vb2_queue queue;
		struct mutex lock;
		struct list_head buf_list;
		spinlock_t buf_lock;
		struct timer_list timer;
		u32 sequence;
	} vb2_info;

};

struct sim_buffer {
	struct vb2_v4l2_buffer vb;
	struct list_head list;
};

static const struct v4l2_format g_sim_fmt_lists[] = {
	{
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.fmt.pix = {
			.pixelformat = V4L2_PIX_FMT_GREY,
			.width = 640,
			.height = 480,
			.bytesperline = 640 * 1,
			.sizeimage = 640 * 480,
		},
	},
	{
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.fmt.pix = {
			.pixelformat = V4L2_PIX_FMT_GREY,
			.width = 320,
			.height = 240,
			.bytesperline = 320 * 1,
			.sizeimage = 320 * 240,
		},
	},
	{
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.fmt.pix = {
			.pixelformat = V4L2_PIX_FMT_YUYV,
			.width = 640,
			.height = 480,
			.bytesperline = 640 * 2,
			.sizeimage = 640 * 480 * 2,
		},
	},
	{
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.fmt.pix = {
			.pixelformat = V4L2_PIX_FMT_RGB24,
			.width = 640,
			.height = 480,
			.bytesperline = 640 * 3,
			.sizeimage = 640 * 480 * 3,
		},
	},
};

/* v4l2文件操作函数 */
static const struct v4l2_file_operations sim_fops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,			// v4l2框架提供的默认函数，这里做手动映射是可以灵活处理，可以自己封装函数，在调用它前后做一些自己的特殊处理
	.release = vb2_fop_release,		// 同上
	.unlocked_ioctl = video_ioctl2,	// 同上，它的作用是分发来自应用层的ioctl， 对默认的ioctl可以处理并分发，比如分发调用到sim_ioctl_ops->vidioc_querycap 
	.mmap = vb2_fop_mmap,			// 同上
	.poll = vb2_fop_poll,			// 同上
};

// 应用层通过ioctl | VIDIOC_QUERYCAP 调用
static int sim_querycap(struct file *file, void *fh, struct v4l2_capability *cap)
{
    strscpy(cap->driver, "v4l2_demo", sizeof(cap->driver));
    strscpy(cap->card, "V4L2 Demo Device", sizeof(cap->card));
    strscpy(cap->bus_info, "platform:v4l2_demo",
            sizeof(cap->bus_info));
    return 0;
}

// 应用层通过ioctl | VIDIOC_ENUM_FMT 调用
static int sim_enum_fmt_vid_cap(struct file *file, void *fh, struct v4l2_fmtdesc *f)
{
	// 应用层会按照index索引，逐个枚举视频格式, 我们这里根据index索引，返回我们支持的视频格式。
	// 思路：定一个全局的数组，里面存放我们支持的视频格式，然后根据index索引，返回我们支持的视频格式
	// 看了下内核驱动里面的其他设计，大致分成两种策略
	// 1. 支持的格式少比如1 - 3种，直接用 static的方式定义在这个枚举函数里面
	// 2. 支持的格式多，用数组的方式定义在全局变量里面
	struct sim_dev *sim_dev = video_drvdata(file);

	sim_dbg(sim_dev->dev, "index = %d, cnt = %d\n", f->index, sim_dev->fmt_lists_cnt);
	if (f->index >= sim_dev->fmt_lists_cnt)
		return -EINVAL;

	f->pixelformat = sim_dev->fmt_lists[f->index].fmt.pix.pixelformat;	// 这个是最重要的

	return 0;
}

static int sim_g_fmt_vid_cap(struct file *file, void *fh, struct v4l2_format *f)
{
	struct sim_dev *sim_dev = video_drvdata(file);

	sim_dbg(sim_dev->dev, "pixelformat = %d\n", sim_dev->cur_fmt.fmt.pix.pixelformat);
	memcpy(f, &sim_dev->cur_fmt, sizeof(struct v4l2_format));
	
	return 0;
}

/* 尝试设置格式 | 逻辑是 应用层根据枚举出来的格式，
   设置一个格式，这个时候需要再校验下用户传下来的参数是否支持 用这个ioctl来校验 
   如果支持，则返回0，否则返回-EINVAL
   告诉用户：你想要的格式我能不能满足；如果不能，我能提供什么最接近的格式。
*/
static int sim_try_fmt_vid_cap(struct file *file, void *fh, struct v4l2_format *f)
{
	int index = 0;
	struct sim_dev *sim_dev = video_drvdata(file);

	sim_dbg(sim_dev->dev, "pixelformat = %d\n", f->fmt.pix.pixelformat);
	
	if(f->type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
		dev_err(sim_dev->dev, 
			"try_fmt_vid_cap: type error f->type = %d, should be V4L2_BUF_TYPE_VIDEO_CAPTURE:%d\n", 
			f->type, V4L2_BUF_TYPE_VIDEO_CAPTURE);
		return -EINVAL;
	}

	// 检查格式
	for(index = 0; index < sim_dev->fmt_lists_cnt; index++) {
		if(f->fmt.pix.pixelformat == sim_dev->fmt_lists[index].fmt.pix.pixelformat
			&& f->fmt.pix.width == sim_dev->fmt_lists[index].fmt.pix.width 
			&& f->fmt.pix.height == sim_dev->fmt_lists[index].fmt.pix.height
			&& f->fmt.pix.field == sim_dev->fmt_lists[index].fmt.pix.field) {
			memcpy(f, &sim_dev->fmt_lists[index], sizeof(struct v4l2_format));
			return 0;
		}
	}

	return -EINVAL;
}

static int sim_s_fmt_vid_cap(struct file *file, void *fh, struct v4l2_format *f)
{
	struct sim_dev *sim_dev = video_drvdata(file);

	sim_dbg(sim_dev->dev, "pixelformat = %d\n", f->fmt.pix.pixelformat);

	int ret = sim_try_fmt_vid_cap(file, NULL, f);
	if(ret < 0) {
		return ret;
	}

	memcpy(&sim_dev->cur_fmt, f, sizeof(struct v4l2_format));

	return 0;
}	

/* V4L2 ioctl 操作 */
static const struct v4l2_ioctl_ops sim_ioctl_ops = {
    .vidioc_querycap = sim_querycap,
	.vidioc_enum_fmt_vid_cap = sim_enum_fmt_vid_cap,
	.vidioc_g_fmt_vid_cap = sim_g_fmt_vid_cap,
	.vidioc_s_fmt_vid_cap = sim_s_fmt_vid_cap,
	.vidioc_try_fmt_vid_cap = sim_try_fmt_vid_cap,

	.vidioc_reqbufs		 = vb2_ioctl_reqbufs,
	.vidioc_create_bufs	 = vb2_ioctl_create_bufs,
	.vidioc_querybuf	 = vb2_ioctl_querybuf,
	.vidioc_qbuf		 = vb2_ioctl_qbuf,
	.vidioc_dqbuf		 = vb2_ioctl_dqbuf,
	.vidioc_expbuf		 = vb2_ioctl_expbuf,
	.vidioc_streamon	 = vb2_ioctl_streamon,
	.vidioc_streamoff	 = vb2_ioctl_streamoff,
	
};

static void sim_set_formats(struct sim_dev *sim_dev)
{
	sim_dev->fmt_lists = g_sim_fmt_lists;
	sim_dev->fmt_lists_cnt = ARRAY_SIZE(g_sim_fmt_lists);

	memcpy(&sim_dev->cur_fmt, &sim_dev->fmt_lists[0], sizeof(struct v4l2_format));
}


static struct sim_dev *vb2_to_sim(struct vb2_queue *q)
{
	return container_of(q, struct sim_dev, vb2_info.queue);
}

static struct sim_buffer *to_sim_buffer(struct vb2_buffer *vb)
{
	return container_of(to_vb2_v4l2_buffer(vb), struct sim_buffer, vb);
}


/* 这个函数是VB2调用管理的，VB2上面才是应用层
   例如：
   应用层通过 VIDIOC_REQBUFS 想要申请10个缓冲区 （num_planes = 0, num_buffers = 10）
   驱动程序需要返回在当前格式下，每个缓冲区的大小，并且返回实际申请的缓冲区数量（num_buffers = 10， num_planes = 1），
   但是不会立马到应用层，因为上层还有VB2，如果VB2申请内存发现内存不够，实际只有6个，那么VB2会再次调用这个函数
   并且参数有变化（num_planes = 1, num_buffers = 6), 这时候驱动需要判断只有6个buffer能不能满足驱动层的最低要求
   如果能返回0，否则直接返回-EINVAL，告诉应用层，我不能满足你的要求。

   PS: 驱动首先有自己最低要求的buffer数量，例如3个, 应用层根据自己的业务需求，可以多申请，但是不一定能申请到
   所以驱动需要判断应用层申请的buffer数量是否满足最低要求，如果不满足，则返回-EINVAL，告诉应用层，我不能满足你的要求。

   参考：linux/include/media/videobuf2-core.h 中的 struct vb2_queue 结构体
*/
static int sim_vb2_queue_setup(struct vb2_queue *q,
	unsigned int *num_buffers,
	unsigned int *num_planes,
	unsigned int sizes[],
	struct device *alloc_devs[])
{
	struct sim_dev *sim = vb2_to_sim(q);

	sim_dbg(sim->dev, "num_buffers = %d, num_planes = %d\n", *num_buffers, *num_planes);

	if (*num_planes)	// 第二次调用
		return sizes[0] < sim->cur_fmt.fmt.pix.sizeimage ? -EINVAL : 0;

	// 第一次调用
	*num_planes = 1;
	sizes[0] = sim->cur_fmt.fmt.pix.sizeimage;

	if (*num_buffers < 2)	// 最低要求2个缓冲区
		*num_buffers = 2;
	return 0;
}

/*  作用: 每次 Buffer 准备进入驱动队列时，检查并完成必要的初始化工作。
	调用时机：应用程序执行 VIDIOC_QBUF | VIDIOC_PREPARE_BUF

	这里应用层程序已经拿到的VB2申请到的buffer了，在提交给驱动，驱动
	需要检查VB2分配的内存是否满足要求。
*/
static int sim_vb2_buf_prepare(struct vb2_buffer *vb)
{
	struct sim_dev *sim = vb2_to_sim(vb->vb2_queue);
	unsigned long size = sim->cur_fmt.fmt.pix.sizeimage;

	sim_dbg(sim->dev, "enter, size = %lu\n", size);

	if (vb2_plane_size(vb, 0) < size)	// 检查VB2分配的内存是否满足要求
		return -EINVAL;
	
	// 这里为什么要重新设置size?
	// 因为VB2申请内存时可能会按照对齐方式申请，所以可能会比实际需要的内存大
	// 所以需要重新设置size，以保证实际使用到的大小
	vb2_set_plane_payload(vb, 0, size);

	return 0;
}

/* 作用: 每次 Buffer 进入驱动队列时，将 Buffer 添加到驱动队列中。
	调用时机：应用程序执行 VIDIOC_QBUF | VIDIOC_PREPARE_BUF
	
	这里应用层程序已经拿到的VB2申请到的buffer了，在提交给驱动，驱动
	这里需要把Buffer加入到驱动层的队列中。可以在这个前后做一些自己的特殊处理。
*/
static void sim_vb2_buf_queue(struct vb2_buffer *vb)
{
	struct sim_dev *sim = vb2_to_sim(vb->vb2_queue);
	struct sim_buffer *buf = to_sim_buffer(vb);

	sim_dbg(sim->dev, "enter\n");

	unsigned long flags;
	spin_lock_irqsave(&sim->vb2_info.buf_lock, flags);
	list_add_tail(&buf->list, &sim->vb2_info.buf_list);
	spin_unlock_irqrestore(&sim->vb2_info.buf_lock, flags);
}


static void fill_frame(unsigned char *vaddr, int width, int height)
{
	// 填充帧数据
	for(int i = 0; i < height; i++) {
		for(int j = 0; j < width; j++) {
			vaddr[i * width + j] = (i * width + j) % 256;
		}
	}
}

static void sim_fill_frame(struct sim_dev *sim, struct sim_buffer *buf)
{
	unsigned char *vaddr = vb2_plane_vaddr(&buf->vb.vb2_buf, 0);
	if (vaddr){
		fill_frame(vaddr, sim->cur_fmt.fmt.pix.width, sim->cur_fmt.fmt.pix.height);
	}

	buf->vb.vb2_buf.timestamp = ktime_get_ns();
	buf->vb.sequence = sim->vb2_info.sequence++;
	vb2_buffer_done(&buf->vb.vb2_buf, VB2_BUF_STATE_DONE);
}

static void sim_vb2_timer_func(struct timer_list *t)
{
	struct sim_dev *sim = from_timer(sim, t, vb2_info.timer);

	// 1. 从队列中取出第一个Buffer
	struct sim_buffer *buf;
	unsigned long flags;
	spin_lock_irqsave(&sim->vb2_info.buf_lock, flags);
	buf = list_first_entry(&sim->vb2_info.buf_list, struct sim_buffer, list);
	list_del_init(&buf->list);	
	spin_unlock_irqrestore(&sim->vb2_info.buf_lock, flags);

	// 2. 填充将Buffer提交给应用层
	sim_fill_frame(sim, buf);

	// 3. 重新设置定时器
	mod_timer(&sim->vb2_info.timer, jiffies + msecs_to_jiffies(30));
}

static int sim_vb2_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct sim_dev *sim = vb2_to_sim(q);
	sim_dbg(sim->dev, "enter\n");

	// 启动定时器
	timer_setup(&sim->vb2_info.timer, sim_vb2_timer_func, 0);
	mod_timer(&sim->vb2_info.timer, jiffies + msecs_to_jiffies(30));
	return 0;
}

static void sim_vb2_stop_streaming(struct vb2_queue *q)
{
	struct sim_buffer *buf, *tmp;
	unsigned long flags;

	struct sim_dev *sim = vb2_to_sim(q);
	sim_dbg(sim->dev, "enter\n");

	// 停止定时器
	del_timer(&sim->vb2_info.timer);


	spin_lock_irqsave(&sim->vb2_info.buf_lock, flags);
	list_for_each_entry_safe(buf, tmp, &sim->vb2_info.buf_list, list) {
		list_del_init(&buf->list);
		vb2_buffer_done(&buf->vb.vb2_buf, VB2_BUF_STATE_ERROR);
	}
	spin_unlock_irqrestore(&sim->vb2_info.buf_lock, flags);
}

static const struct vb2_ops sim_vb2_ops = {
	.queue_setup = sim_vb2_queue_setup,
	.buf_prepare = sim_vb2_buf_prepare,
	.buf_queue = sim_vb2_buf_queue,
	.start_streaming = sim_vb2_start_streaming,
	.stop_streaming = sim_vb2_stop_streaming,
};

static int sim_vb2_queue_init(struct vb2_queue *q, struct sim_dev *sim_dev)
{
	mutex_init(&sim_dev->vb2_info.lock);
	spin_lock_init(&sim_dev->vb2_info.buf_lock);
	INIT_LIST_HEAD(&sim_dev->vb2_info.buf_list);

	q->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	q->io_modes = VB2_MMAP | VB2_USERPTR | VB2_DMABUF;
	q->drv_priv = sim_dev;
	q->buf_struct_size = sizeof(struct sim_buffer);
	q->ops = &sim_vb2_ops;
	q->mem_ops = &vb2_vmalloc_memops;
	q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	q->lock = &sim_dev->vb2_info.lock;
	q->dev = sim_dev->dev;

	return vb2_queue_init(q);
}

static int sim_probe(struct platform_device *pdev)
{
    dev_info(&pdev->dev, "probe\n");

	int ret = 0;
	struct sim_dev *sim_dev = devm_kzalloc(&pdev->dev, sizeof(*sim_dev), GFP_KERNEL);
	if (!sim_dev) {
		dev_err(&pdev->dev, "Failed to allocate sim device\n");
		return -ENOMEM;
	}

	sim_dev->dev = &pdev->dev;

	/* 1. v4l2_device */
	ret = v4l2_device_register(&pdev->dev, &sim_dev->v4l2_dev);
	if (ret) {
		dev_err(&pdev->dev, "Failed to register v4l2 device\n");
		goto err;
	}

	ret = sim_vb2_queue_init(&sim_dev->vb2_info.queue, sim_dev);
	if (ret) {
		dev_err(&pdev->dev, "Failed to initialize VB queue\n");
		goto err;
	}

	/* 2. video_device */
	struct video_device *vdev = &sim_dev->vdev;					// 视频设备
	strscpy(vdev->name, DRV_NAME, sizeof(vdev->name));			// 名称sysfs使用 /sys/class/video4linux/video0/name
	vdev->v4l2_dev = &sim_dev->v4l2_dev;						/* v4l2设备 */
	vdev->fops = &sim_fops;										/* 文件操作函数 提供基本的open/close */
	vdev->ioctl_ops = &sim_ioctl_ops;							/* V4L2 ioctl 操作 */
	vdev->release = video_device_release_empty;					/* 释放视频设备, 还有另一个是video_device_release, 是针对指针申请内存方式释放内存的接口，这里我们是直接定义的变量，不需要释放所有用空函数占位 */
	vdev->device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;					/* 设备能力，是视频采集设备 还是输出设备 还是其他的 */
	vdev->queue = &sim_dev->vb2_info.queue;						/* 队列 */
	ret = video_register_device(vdev, VFL_TYPE_VIDEO, -1);
	if (ret) {
		dev_err(&pdev->dev, "Failed to register video device\n");
		goto video_err;
	}

	platform_set_drvdata(pdev, sim_dev);
	video_set_drvdata(vdev, sim_dev);
	sim_set_formats(sim_dev);

	dev_info(&pdev->dev, "video device registered\n");
	return 0;

video_err:
	v4l2_device_unregister(&sim_dev->v4l2_dev);

err:
	devm_kfree(&pdev->dev, sim_dev);

	return ret;
}

static void sim_remove(struct platform_device *pdev)
{
    dev_info(&pdev->dev, "remove\n");
	struct sim_dev *sim_dev = platform_get_drvdata(pdev);
	if (!sim_dev) {
		dev_err(&pdev->dev, "sim_dev is NULL\n");
		return;
	}
	video_unregister_device(&sim_dev->vdev);
	v4l2_device_unregister(&sim_dev->v4l2_dev);
	// devm_kfree(&pdev->dev, sim_dev);		// 不要使用 devm_kfree，devm_kzalloc 会自动释放
	dev_info(&pdev->dev, "remove done\n");
}	

static struct platform_driver sim_driver = {
	.probe  = sim_probe,
	.remove = sim_remove,
	.driver = {
		.name = DRV_NAME,
	},
};


static int __init sim_init(void)
{
	int ret;

	ret = platform_driver_register(&sim_driver);
	if (ret)
		return ret;

	sim_pdev = platform_device_register_simple(DRV_NAME, -1, NULL, 0);
	if (IS_ERR(sim_pdev)) {
		platform_driver_unregister(&sim_driver);
		return PTR_ERR(sim_pdev);
	}
	return 0;
}

static void __exit sim_exit(void)
{
	platform_device_unregister(sim_pdev);
	platform_driver_unregister(&sim_driver);
}

module_init(sim_init);
module_exit(sim_exit);

MODULE_AUTHOR("UP3D");
MODULE_DESCRIPTION("Virtual V4L2 camera with media framework, dual resolution, exposure/brightness");
MODULE_LICENSE("GPL");