// SPDX-License-Identifier: BSD-3-Clause
/* Copyright (c) 2022-2023, Stephan Gerhold <stephan@gerhold.net> */

#include <debug.h>
#include <dev/fbcon.h>
#include <mdp4.h>
#include <string.h>
#include <target/display.h>

#include <lk2nd/init.h>

#include "device.h"

static void mdss_spi_flush(void)
{
	mdss_spi_on(NULL, fbcon_display());
}

static void lk2nd_device2nd_init_spi_display(void)
{
	static struct fbcon_config fb;
	int ret;

	if (strcmp(lk2nd_dev.panel.intf, "spi"))
		return;

	if (!lk2nd_dev.panel.initialized) {
		dprintf(CRITICAL, "SPI display not initialized by previous bootloader\n");
		return;
	}

	/*
	 * The display geometry can be overridden with the "lk2nd,spi-display"
	 * device tree property (<width height bpp>). Fall back to the common
	 * 240x320 RGB565 configuration when it is not set.
	 */
	fb.base = (void*)MIPI_FB_ADDR;
	fb.width = lk2nd_dev.spi_width ? lk2nd_dev.spi_width : 240;
	fb.height = lk2nd_dev.spi_height ? lk2nd_dev.spi_height : 320;
	fb.stride = fb.width;
	fb.bpp = lk2nd_dev.spi_bpp ? lk2nd_dev.spi_bpp : 16;

	switch (fb.bpp) {
	case 16:
		fb.format = FB_FORMAT_RGB565;
		break;
	case 24:
	case 32:
		fb.format = FB_FORMAT_RGB888;
		break;
	default:
		dprintf(CRITICAL, "Unsupported SPI display bpp: %u\n", fb.bpp);
		return;
	}
	fb.update_start = mdss_spi_flush;

	ret = mdss_spi_init();
	if (ret) {
		dprintf(CRITICAL, "Failed to initialize SPI bus: %d\n", ret);
		return;
	}

	fbcon_setup(&fb);
}
LK2ND_INIT(lk2nd_device2nd_init_spi_display);
