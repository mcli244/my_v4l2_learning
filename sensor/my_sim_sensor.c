// SPDX-License-Identifier: GPL-2.0
/*
* my_sim_sensor — 独立虚拟 Sensor 子设备驱动（基础框架）
*
* 角色: V4L2 subdev（传感器层），通过设备树 + v4l2-async 与采集驱动绑定。
*
* 对应设备树示例:
*   sim_sensor: sim-sensor {
*       compatible = "up3d,sim-sensor";
*       status = "okay";
*       port {
*           sim_sensor_out: endpoint {
*               remote-endpoint = <&sim_capture_in>;
*           };
*       };
*   };
*/

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/mutex.h>

#include <media/media-entity.h>
#include <media/v4l2-async.h>
#include <media/v4l2-subdev.h>


#define SIM_SENSOR_NAME		"my-sim-sensor"
#define SIM_SENSOR_PAD_SOURCE	0

#define SIM_SENSOR_MBUS_CODE	MEDIA_BUS_FMT_Y8_1X8
#define SIM_SENSOR_MIN_WIDTH	640
#define SIM_SENSOR_MAX_WIDTH	1920
#define SIM_SENSOR_MIN_HEIGHT	480
#define SIM_SENSOR_MAX_HEIGHT	1080

#define SIM_SENSOR_WIDTH	832
#define SIM_SENSOR_HEIGHT	608

struct sim_sensor {
    struct device *dev;
    struct v4l2_subdev sd;
    struct media_pad pad;		/* SOURCE pad */
};


static inline struct sim_sensor *sd_to_sensor(struct v4l2_subdev *sd)
{
    return container_of(sd, struct sim_sensor, sd);
}

static int sim_sensor_s_stream(struct v4l2_subdev *sd, int enable)
{
    struct sim_sensor *s = sd_to_sensor(sd);
    dev_info(s->dev, "s_stream %d\n", enable);
    return 0;
}

static const struct v4l2_subdev_video_ops sim_sensor_video_ops = {
    .s_stream = sim_sensor_s_stream,
};

/* 枚举传感器支持的像素格式 
    这个与capture(video)驱动中的枚举格式的区别如下
    1. 这里仅仅代表sensor的输出数据格式
    2. 而capture(video)驱动中的枚举格式代表的是采集到vb2中的数据格式，可能经过ISP等其他单元处理后，格式发生变化
    sensor和capture中间可能还会加入ISP等其他单元，所有到最终的capture不一定还是sensor的输出格式
*/
static int sim_sensor_enum_mbus_code(struct v4l2_subdev *sd,
    struct v4l2_subdev_state *state,
    struct v4l2_subdev_mbus_code_enum *code)
{
    struct sim_sensor *s = sd_to_sensor(sd);
    dev_info(s->dev, "index %d\n", code->index);
    code->code = SIM_SENSOR_MBUS_CODE;
    return 0;
}

static int sim_sensor_enum_frame_size(struct v4l2_subdev *sd,
    struct v4l2_subdev_state *state,
    struct v4l2_subdev_frame_size_enum *fse)
{
    struct sim_sensor *s = sd_to_sensor(sd);
    dev_info(s->dev, "index %d\n", fse->index);

    fse->code = SIM_SENSOR_MBUS_CODE;
    fse->min_width = SIM_SENSOR_MIN_WIDTH;
    fse->max_width = SIM_SENSOR_MAX_WIDTH;
    fse->min_height = SIM_SENSOR_MIN_HEIGHT;
    fse->max_height = SIM_SENSOR_MAX_HEIGHT;

    return 0;
}


/**
 * 获取传感器当前的格式
 */
static int sim_sensor_get_fmt(struct v4l2_subdev *sd,
    struct v4l2_subdev_state *state,
    struct v4l2_subdev_format *format)
{
    struct sim_sensor *s = sd_to_sensor(sd);
    dev_info(s->dev, "pad %d\n", format->pad);

    format->format.code = SIM_SENSOR_MBUS_CODE;
    format->format.width = SIM_SENSOR_WIDTH;
    format->format.height = SIM_SENSOR_HEIGHT;
    return 0;
}

static int sim_sensor_set_fmt(struct v4l2_subdev *sd,
    struct v4l2_subdev_state *state,
    struct v4l2_subdev_format *format)
{
    struct sim_sensor *s = sd_to_sensor(sd);
    dev_info(s->dev, "pad %d\n", format->pad);

    dev_info(s->dev, "format.code %d\n", format->format.code);
    dev_info(s->dev, "format.width %d\n", format->format.width);
    dev_info(s->dev, "format.height %d\n", format->format.height);

    // TODO: 检查format.code是否支持，如果不支持，则返回错误

    return 0;
}

static const struct v4l2_subdev_pad_ops sim_sensor_pad_ops = {
    .enum_mbus_code = sim_sensor_enum_mbus_code,
    .enum_frame_size = sim_sensor_enum_frame_size,
    .get_fmt = sim_sensor_get_fmt,
    .set_fmt = sim_sensor_set_fmt,
};

static const struct v4l2_subdev_ops sim_sensor_subdev_ops = {
    .video = &sim_sensor_video_ops,
    .pad = &sim_sensor_pad_ops,
};

static int sim_sensor_probe(struct platform_device *pdev)
{
    struct sim_sensor *s;
    int ret;

    s = devm_kzalloc(&pdev->dev, sizeof(*s), GFP_KERNEL);
    if (!s)
        return -ENOMEM;

    s->dev = &pdev->dev;
    platform_set_drvdata(pdev, s);

    /* 1. 初始化 v4l2_subdev */
    v4l2_subdev_init(&s->sd, &sim_sensor_subdev_ops);
    s->sd.owner = THIS_MODULE;
	s->sd.dev = &pdev->dev;
	s->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;  // 告诉v4l2框架，这个subdev需要一个设备节点 /dev/v4l2-subdev0
	strscpy(s->sd.name, SIM_SENSOR_NAME, sizeof(s->sd.name));

    /* 2. 初始化媒体实体entity（1 个 SOURCE pad） */
	s->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR; // 告诉v4l2框架，这个subdev是一个传感器
	s->pad.flags = MEDIA_PAD_FL_SOURCE;             // 告诉v4l2框架，这个pad是一个SOURCE pad 是输出数据的源头
	ret = media_entity_pads_init(&s->sd.entity, 1, &s->pad); // 初始化媒体实体entity（1 个 SOURCE pad）
	if (ret)
		return ret;

    /* 3. 分配 subdev state（TRY 格式需要） */
	ret = v4l2_subdev_init_finalize(&s->sd);        // 启用状态管理机制 (TOTO: 没搞明白 后续再研究)
	if (ret)
		goto err_entity;

    /* 4. 挂入 v4l2-async 异步框架，等待采集驱动按设备树匹配绑定 */
	ret = v4l2_async_register_subdev(&s->sd);
	if (ret)
		goto err_subdev;

	dev_info(&pdev->dev, "sim_sensor registered\n");
	return 0;

err_subdev:
	v4l2_subdev_cleanup(&s->sd);
err_entity:
	media_entity_cleanup(&s->sd.entity);
	return ret;
}

static void sim_sensor_remove(struct platform_device *pdev)
{
    struct sim_sensor *s = platform_get_drvdata(pdev);
    v4l2_async_unregister_subdev(&s->sd);
    v4l2_subdev_cleanup(&s->sd);
    media_entity_cleanup(&s->sd.entity);
    dev_info(&pdev->dev, "sim_sensor removed\n");
}

static const struct of_device_id sim_sensor_of_match[] = {
    { .compatible = "up3d,sim-sensor" },
    { /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, sim_sensor_of_match);

static struct platform_driver sim_sensor_driver = {
    .probe = sim_sensor_probe,
    .remove = sim_sensor_remove,
    .driver = {
        .name = SIM_SENSOR_NAME,
        .of_match_table = sim_sensor_of_match,
    },
};

module_platform_driver(sim_sensor_driver);

MODULE_AUTHOR("UP3D");
MODULE_DESCRIPTION("Virtual V4L2 sensor subdev driver");
MODULE_LICENSE("GPL");
