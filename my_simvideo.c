#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>

#include <media/v4l2-device.h>
#include <media/v4l2-dev.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-fh.h>
#include <linux/videodev2.h>

#define DRV_NAME		"my-simvideo"

static struct platform_device *sim_pdev;

struct sim_dev {
	struct device *dev;
	struct video_device vdev;
	struct v4l2_device v4l2_dev;
	struct v4l2_format cur_fmt;
	const struct v4l2_format *fmt_lists;
	int fmt_lists_cnt;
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
	.release = v4l2_fh_release,		// 同上
	.unlocked_ioctl = video_ioctl2,	// 同上，它的作用是分发来自应用层的ioctl， 对默认的ioctl可以处理并分发，比如分发调用到sim_ioctl_ops->vidioc_querycap 
};

// 应用层通过ioctl | VIDIOC_QUERYCAP 调用
static int sim_querycap(struct file *file, void *fh, struct v4l2_capability *cap)
{
    strscpy(cap->driver, "v4l2_demo", sizeof(cap->driver));
    strscpy(cap->card, "V4L2 Demo Device", sizeof(cap->card));
    strscpy(cap->bus_info, "platform:v4l2_demo",
            sizeof(cap->bus_info));

    cap->device_caps = V4L2_CAP_VIDEO_CAPTURE;

    cap->capabilities = V4L2_CAP_VIDEO_CAPTURE |
                        V4L2_CAP_DEVICE_CAPS;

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

	dev_dbg(sim_dev->dev, "enum_fmt_vid_cap: index = %d, cnt = %d\n", f->index, sim_dev->fmt_lists_cnt);
	if (f->index >= sim_dev->fmt_lists_cnt)
		return -EINVAL;

	f->pixelformat = sim_dev->fmt_lists[f->index].fmt.pix.pixelformat;	// 这个是最重要的

	return 0;
}

static int sim_g_fmt_vid_cap(struct file *file, void *fh, struct v4l2_format *f)
{
	struct sim_dev *sim_dev = video_drvdata(file);

	dev_dbg(sim_dev->dev, "g_fmt_vid_cap: pixelformat = %d\n", sim_dev->cur_fmt.fmt.pix.pixelformat);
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

	dev_dbg(sim_dev->dev, "try_fmt_vid_cap: pixelformat = %d\n", f->fmt.pix.pixelformat);
	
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

	dev_dbg(sim_dev->dev, "s_fmt_vid_cap: pixelformat = %d\n", f->fmt.pix.pixelformat);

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
	
};

static void sim_set_formats(struct sim_dev *sim_dev)
{
	sim_dev->fmt_lists = g_sim_fmt_lists;
	sim_dev->fmt_lists_cnt = ARRAY_SIZE(g_sim_fmt_lists);

	memcpy(&sim_dev->cur_fmt, &sim_dev->fmt_lists[0], sizeof(struct v4l2_format));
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

	/* 1. v4l2_device */
	ret = v4l2_device_register(&pdev->dev, &sim_dev->v4l2_dev);
	if (ret) {
		dev_err(&pdev->dev, "Failed to register v4l2 device\n");
		goto err;
	}

	/* 2. video_device */
	struct video_device *vdev = &sim_dev->vdev;					// 视频设备
	strscpy(vdev->name, DRV_NAME, sizeof(vdev->name));			// 名称sysfs使用 /sys/class/video4linux/video0/name
	vdev->v4l2_dev = &sim_dev->v4l2_dev;						/* v4l2设备 */
	vdev->fops = &sim_fops;										/* 文件操作函数 提供基本的open/close */
	vdev->ioctl_ops = &sim_ioctl_ops;							/* V4L2 ioctl 操作 */
	vdev->release = video_device_release_empty;					/* 释放视频设备, 还有另一个是video_device_release, 是针对指针申请内存方式释放内存的接口，这里我们是直接定义的变量，不需要释放所有用空函数占位 */
	vdev->device_caps = V4L2_CAP_VIDEO_CAPTURE;					/* 设备能力，是视频采集设备 还是输出设备 还是其他的 */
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