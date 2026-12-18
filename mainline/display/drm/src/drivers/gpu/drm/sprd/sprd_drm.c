// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2020 Unisoc Inc.
 */

#include <linux/aperture.h>
#include <linux/component.h>
#include <linux/dma-mapping.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_graph.h>
#include <linux/platform_device.h>

#include <drm/drm_atomic_helper.h>
#include <drm/clients/drm_client_setup.h>
#include <drm/drm_drv.h>
#include <drm/drm_fbdev_dma.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_of.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_vblank.h>

#include "sprd_drm.h"
#include "sprd_dpu.h"

#define DRIVER_NAME	"sprd"
#define DRIVER_DESC	"Spreadtrum SoCs' DRM Driver"
#define DRIVER_MAJOR	1
#define DRIVER_MINOR	0

static const struct drm_mode_config_helper_funcs sprd_drm_mode_config_helper = {
	.atomic_commit_tail = drm_atomic_helper_commit_tail_rpm,
};

static const struct drm_mode_config_funcs sprd_drm_mode_config_funcs = {
	.fb_create = drm_gem_fb_create,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static void sprd_drm_mode_config_init(struct drm_device *drm)
{
	drm->mode_config.min_width = 0;
	drm->mode_config.min_height = 0;
	drm->mode_config.max_width = 8192;
	drm->mode_config.max_height = 8192;

	drm->mode_config.funcs = &sprd_drm_mode_config_funcs;
	drm->mode_config.helper_private = &sprd_drm_mode_config_helper;
}

DEFINE_DRM_GEM_DMA_FOPS(sprd_drm_fops);

static struct drm_driver sprd_drm_drv = {
	.driver_features	= DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
	.fops			= &sprd_drm_fops,

	/* GEM Operations */
	DRM_GEM_DMA_DRIVER_OPS,
	DRM_FBDEV_DMA_DRIVER_OPS,

	.name			= DRIVER_NAME,
	.desc			= DRIVER_DESC,
	.major			= DRIVER_MAJOR,
	.minor			= DRIVER_MINOR,
};

static int sprd_drm_bind(struct device *dev)
{
	struct platform_device *pdev = to_platform_device(dev);
	struct drm_device *drm;
	struct sprd_drm *sprd;
	int ret;

	dev_info(dev, "sprd-drm: master bind start\n");

	sprd = devm_drm_dev_alloc(dev, &sprd_drm_drv, struct sprd_drm, drm);
	if (IS_ERR(sprd)) {
		dev_err(dev, "sprd-drm: drm_dev_alloc failed: %ld\n", PTR_ERR(sprd));
		return PTR_ERR(sprd);
	}

	drm = &sprd->drm;
	platform_set_drvdata(pdev, drm);

	/*
	 * Layer address registers are 32 bit and scanout runs with the IOMMU
	 * bypassed (ums512), so GEM buffers must be physically below 4 GiB.
	 */
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret) {
		dev_err(dev, "sprd-drm: 32-bit dma mask failed: %d\n", ret);
		return ret;
	}

	ret = drmm_mode_config_init(drm);
	if (ret) {
		dev_err(dev, "sprd-drm: mode_config_init failed: %d\n", ret);
		return ret;
	}

	sprd_drm_mode_config_init(drm);

	/* bind and init sub drivers */
	ret = component_bind_all(drm->dev, drm);
	if (ret) {
		drm_err(drm, "sprd-drm: component_bind_all failed: %d\n", ret);
		return ret;
	}
	dev_info(dev, "sprd-drm: all components bound (%u crtc, %u encoder, %u connector)\n",
		 drm->mode_config.num_crtc, drm->mode_config.num_encoder,
		 drm->mode_config.num_connector);

	/* vblank init (not with sprd_dpu.irq_off: no vblank source -> no_vblank commits) */
	if (sprd_dpu_irq_off) {
		dev_info(dev, "sprd-drm: sprd_dpu.irq_off=1, no vblank support\n");
	} else {
		ret = drm_vblank_init(drm, drm->mode_config.num_crtc);
		if (ret) {
			drm_err(drm, "sprd-drm: vblank init failed: %d\n", ret);
			goto err_unbind_all;
		}
	}

	/* reset all the states of crtc/plane/encoder/connector */
	drm_mode_config_reset(drm);

	/* init kms poll for handling hpd */
	drm_kms_helper_poll_init(drm);

	/* take over from simpledrm/simplefb on the bootloader logo buffer */
	ret = aperture_remove_all_conflicting_devices(sprd_drm_drv.name);
	if (ret)
		drm_warn(drm, "failed to remove firmware framebuffers: %d\n", ret);
	else
		dev_info(dev, "sprd-drm: firmware framebuffers (simpledrm) removed\n");

	ret = drm_dev_register(drm, 0);
	if (ret < 0) {
		dev_err(dev, "sprd-drm: drm_dev_register failed: %d\n", ret);
		goto err_kms_helper_poll_fini;
	}
	dev_info(dev, "sprd-drm: registered DRM minor %d\n", drm->primary->index);

	drm_client_setup(drm, NULL);
	dev_info(dev, "sprd-drm: master bind done, fbdev client set up\n");

	return 0;

err_kms_helper_poll_fini:
	drm_kms_helper_poll_fini(drm);
err_unbind_all:
	component_unbind_all(drm->dev, drm);
	return ret;
}

static void sprd_drm_unbind(struct device *dev)
{
	struct drm_device *drm = dev_get_drvdata(dev);

	drm_dev_unregister(drm);

	drm_kms_helper_poll_fini(drm);

	component_unbind_all(drm->dev, drm);
}

static const struct component_master_ops drm_component_ops = {
	.bind = sprd_drm_bind,
	.unbind = sprd_drm_unbind,
};

/*
 * drm_of_component_probe() adds the node that "ports" points at (the DPU's
 * "port" node, per the sprd,display-subsystem binding) as the CRTC match data,
 * not the DPU device node. component_compare_of() wants dev->of_node == data,
 * which never holds for a port node, so the aggregate never completed and the
 * master bind never ran, silently (test 69). Match a port (or endpoint) node
 * against the device that owns it.
 */
static int sprd_drm_compare_of(struct device *dev, void *data)
{
	struct device_node *np = data;
	struct device_node *owner = NULL;

	if (!dev->of_node)
		return 0;
	if (dev->of_node == np)
		owner = np;
	else if (of_node_name_eq(np, "port") && np->parent == dev->of_node)
		owner = np->parent;
	else if (of_node_name_eq(np, "endpoint") && np->parent &&
		 np->parent->parent == dev->of_node)
		owner = np->parent->parent;
	if (!owner)
		return 0;

	pr_info("sprd-drm: component match %pOF -> %s (%s)\n", np, dev_name(dev),
		dev->driver ? dev->driver->name : "no driver");
	return 1;
}

static int sprd_drm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *port;
	int i, ret;

	for (i = 0; (port = of_parse_phandle(dev->of_node, "ports", i)); i++) {
		dev_info(dev, "sprd-drm: ports[%d] = %pOF (owner %pOF)\n", i, port, port->parent);
		of_node_put(port);
	}

	ret = drm_of_component_probe(dev, sprd_drm_compare_of, &drm_component_ops);
	if (ret)
		dev_err(dev, "sprd-drm: component master add failed: %d\n", ret);
	else
		dev_info(dev, "sprd-drm: component master added, waiting for dpu + dsi\n");
	return ret;
}

static void sprd_drm_remove(struct platform_device *pdev)
{
	component_master_del(&pdev->dev, &drm_component_ops);
}

static void sprd_drm_shutdown(struct platform_device *pdev)
{
	struct drm_device *drm = platform_get_drvdata(pdev);

	if (!drm) {
		dev_warn(&pdev->dev, "drm device is not available, no shutdown\n");
		return;
	}

	drm_atomic_helper_shutdown(drm);
}

static const struct of_device_id drm_match_table[] = {
	{ .compatible = "sprd,display-subsystem", },
	{ /* sentinel */ },
};
MODULE_DEVICE_TABLE(of, drm_match_table);

static struct platform_driver sprd_drm_driver = {
	.probe = sprd_drm_probe,
	.remove = sprd_drm_remove,
	.shutdown = sprd_drm_shutdown,
	.driver = {
		.name = "sprd-drm-drv",
		.of_match_table = drm_match_table,
	},
};

static struct platform_driver *sprd_drm_drivers[]  = {
	&sprd_drm_driver,
	&sprd_dpu_driver,
	&sprd_dsi_driver,
};

static int __init sprd_drm_init(void)
{
	if (drm_firmware_drivers_only())
		return -ENODEV;

	return platform_register_drivers(sprd_drm_drivers,
					ARRAY_SIZE(sprd_drm_drivers));
}

static void __exit sprd_drm_exit(void)
{
	platform_unregister_drivers(sprd_drm_drivers,
				    ARRAY_SIZE(sprd_drm_drivers));
}

module_init(sprd_drm_init);
module_exit(sprd_drm_exit);

MODULE_AUTHOR("Leon He <leon.he@unisoc.com>");
MODULE_AUTHOR("Kevin Tang <kevin.tang@unisoc.com>");
MODULE_DESCRIPTION("Unisoc DRM KMS Master Driver");
MODULE_LICENSE("GPL v2");
