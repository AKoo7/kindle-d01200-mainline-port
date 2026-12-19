// SPDX-License-Identifier: GPL-2.0
/*
 * Amazon Kindle Touch (D01200 / board Whitney) i.MX50 EPDC framebuffer driver.
 *
 * Ported from the Amazon GPL release 5.3.2.1 linux-2.6.31 driver
 * drivers/video/mxc/mxc_epdc_fb.c (Copyright Freescale Semiconductor and
 * Amazon Technologies).  The original driver used the i.MX PxP DMA engine to
 * convert and rotate the 8-bit framebuffer into the EPDC update buffer.  This
 * port performs that conversion in software and drives the EPDC
 * synchronously, since mainline Linux has neither an EPDC driver nor a PxP
 * dmaengine API.  It is intentionally a bring-up driver for the Kindle Touch
 * panel (ED060SCG 800x600 native, 600x800 rotated framebuffer, 25C built-in
 * waveform).
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/io.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/regulator/consumer.h>
#include <linux/firmware.h>
#include <linux/dma-mapping.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/fb.h>
#include <uapi/linux/mxcfb.h>

#include "epdc_regs.h"

void __iomem *epdc_base;

#define DRIVER_NAME		"mxc_epdc_fb"
#define EPDC_WAVEFORM_FW	"builtin_wrf.bin"

#define PANEL_W			800
#define PANEL_H			600
#define FB_W			600
#define FB_H			800
#define FB_VIRT_W		ALIGN(FB_W, 32)
#define FB_VIRT_H		(ALIGN(FB_H, 128) * FB_NUM_SCREENS)
#define FB_NUM_SCREENS		4

#define EPDC_MAX_PIX_SIZE	544768	/* PAGE_ALIGN(608 * 896) */
#define EPDC_MAP_SIZE		(EPDC_MAX_PIX_SIZE * FB_NUM_SCREENS)
#define EPDC_WB_SIZE		(PANEL_W * PANEL_H * 2)
#define EPDC_WAVEFORM_DATA_OFFS	50
/*
 * Panel VCOM from the Amazon panel data in the panel SPI flash
 * ("-2.22" on the ED060SCGT1 panel) -> selector 222 * 10 mV = 2.22 V.
 * Note: the mainline TPS65185 regulator uses real microvolts (10 mV steps).
 */
#define EPDC_VCOM_UV		2220000

#define EPDC_IRQ_WB		EPDC_IRQ_WB_CMPLT_IRQ

struct waveform_data_header {
	unsigned int wi0;
	unsigned int wi1;
	unsigned int wi2;
	unsigned int wi3;
	unsigned int wi4;
	unsigned int wi5;
	unsigned int wi6;
	unsigned int xwia:24;
	unsigned int cs1:8;
	unsigned int wmta:24;
	unsigned int fvsn:8;
	unsigned int luts:8;
	unsigned int mc:8;
	unsigned int trc:8;
	unsigned int reserved0_0:8;
	unsigned int eb:8;
	unsigned int sb:8;
	unsigned int reserved0_1:8;
	unsigned int reserved0_2:8;
	unsigned int reserved0_3:8;
	unsigned int reserved0_4:8;
	unsigned int reserved0_5:8;
	unsigned int cs2:8;
};

struct epdc_fb {
	struct device *dev;
	struct fb_info *info;
	struct mutex lock;
	struct clk *pll_clk;
	void __iomem *ccm;

	struct regulator *vposneg;
	struct regulator *vcom;

	void *fb_mem;
	dma_addr_t wf_phys;
	void *wf_virt;
	size_t wf_size;
	dma_addr_t wb_phys;
	void *wb_virt;
	dma_addr_t upd_phys;
	void *upd_virt;

	bool powered;
	bool hw_ready;
	bool use_cmap;
	u8 lut_map[256];

	u8 temp_bounds[256];
	unsigned int temp_entries;
	unsigned int temp_index;

	struct mxcfb_waveform_modes wv_modes;
	u32 pseudo_palette[16];

	unsigned int fb_offset;
	int blank;
	int pwrdown_delay;
	int pause;
};

static const struct mxcfb_waveform_modes default_wv_modes = {
	.mode_init	= 0,
	.mode_du	= 1,
	.mode_gc4	= 2,
	.mode_gc8	= 2,
	.mode_gc16	= 2,
	.mode_gc16_fast	= 2,
	.mode_gc32	= 2,
	.mode_gl16	= 2,
	.mode_gl16_fast	= 2,
	.mode_a2	= 1,
	.mode_du4	= 2,
};

static inline void epdc_clear_interrupts(void)
{
	writel(0, EPDC_IRQ_CLEAR);
	writel(0, EPDC_IRQ_MASK);
	writel(0, EPDC_IRQ);
}

static inline void epdc_set_temp(u32 temp)
{
	writel(temp, EPDC_TEMP);
}

static inline bool epdc_is_lut_active(u32 lut_num)
{
	return !!(readl(EPDC_STATUS_LUTS) & (1u << lut_num));
}

static void epdc_submit_update_regs(u32 lut_num, u32 waveform_mode,
				    u32 update_mode, bool use_fixed,
				    u8 fixed_pixel)
{
	u32 reg_val = 0;

	if (use_fixed) {
		reg_val = ((fixed_pixel << EPDC_UPD_FIXED_FIXNP_OFFSET) &
			   EPDC_UPD_FIXED_FIXNP_MASK) |
			  EPDC_UPD_FIXED_FIXNP_EN;
		writel(reg_val, EPDC_UPD_FIXED);
		reg_val = EPDC_UPD_CTRL_USE_FIXED;
	} else {
		writel(0, EPDC_UPD_FIXED);
	}

	reg_val |= ((lut_num << EPDC_UPD_CTRL_LUT_SEL_OFFSET) &
		    EPDC_UPD_CTRL_LUT_SEL_MASK) |
		   ((waveform_mode << EPDC_UPD_CTRL_WAVEFORM_MODE_OFFSET) &
		    EPDC_UPD_CTRL_WAVEFORM_MODE_MASK) |
		   (update_mode & 0xff);

	writel(reg_val, EPDC_UPD_CTRL);
}

static void epdc_set_horizontal_timing(u32 horiz_start, u32 horiz_end,
				       u32 hsync_width, u32 hsync_line_length)
{
	u32 reg_val;

	reg_val = ((hsync_width << EPDC_TCE_HSCAN1_LINE_SYNC_WIDTH_OFFSET) &
		   EPDC_TCE_HSCAN1_LINE_SYNC_WIDTH_MASK) |
		  ((hsync_line_length << EPDC_TCE_HSCAN1_LINE_SYNC_OFFSET) &
		   EPDC_TCE_HSCAN1_LINE_SYNC_MASK);
	writel(reg_val, EPDC_TCE_HSCAN1);

	reg_val = ((horiz_start << EPDC_TCE_HSCAN2_LINE_BEGIN_OFFSET) &
		   EPDC_TCE_HSCAN2_LINE_BEGIN_MASK) |
		  ((horiz_end << EPDC_TCE_HSCAN2_LINE_END_OFFSET) &
		   EPDC_TCE_HSCAN2_LINE_END_MASK);
	writel(reg_val, EPDC_TCE_HSCAN2);
}

static void epdc_set_vertical_timing(u32 vert_start, u32 vert_end,
				     u32 vsync_width)
{
	u32 reg_val;

	reg_val = ((vert_start << EPDC_TCE_VSCAN_FRAME_BEGIN_OFFSET) &
		   EPDC_TCE_VSCAN_FRAME_BEGIN_MASK) |
		  ((vert_end << EPDC_TCE_VSCAN_FRAME_END_OFFSET) &
		   EPDC_TCE_VSCAN_FRAME_END_MASK) |
		  ((vsync_width << EPDC_TCE_VSCAN_FRAME_SYNC_OFFSET) &
		   EPDC_TCE_VSCAN_FRAME_SYNC_MASK);
	writel(reg_val, EPDC_TCE_VSCAN);
}

/*
 * Panel mode "E60_V220_WJ" from the Amazon mx50_yoshi board file.
 * Native resolution 800x600, refresh 85 Hz, pixclock 32 MHz.
 */
static void epdc_init_settings(struct epdc_fb *fb)
{
	u32 reg_val;
	int i;

	/* Reset */
	writel(EPDC_CTRL_SFTRST, EPDC_CTRL_SET);
	for (i = 0; i < 1000; i++) {
		if (readl(EPDC_CTRL) & EPDC_CTRL_CLKGATE)
			break;
		udelay(10);
	}
	if (!(readl(EPDC_CTRL) & EPDC_CTRL_CLKGATE))
		dev_warn(fb->dev, "SFTRST did not set CLKGATE (ctrl=0x%x)\n",
			 readl(EPDC_CTRL));

	writel(EPDC_CTRL_SFTRST, EPDC_CTRL_CLEAR);
	writel(EPDC_CTRL_CLKGATE, EPDC_CTRL_CLEAR);
	for (i = 0; i < 1000; i++) {
		if (!(readl(EPDC_CTRL) &
		      (EPDC_CTRL_SFTRST | EPDC_CTRL_CLKGATE)))
			break;
		udelay(10);
	}

	/* EPDC_CTRL: no data swizzling */
	reg_val = readl(EPDC_CTRL);
	reg_val &= ~(EPDC_CTRL_UPD_DATA_SWIZZLE_MASK |
		     EPDC_CTRL_LUT_DATA_SWIZZLE_MASK);
	reg_val |= EPDC_CTRL_UPD_DATA_SWIZZLE_NO_SWAP |
		   EPDC_CTRL_LUT_DATA_SWIZZLE_NO_SWAP;
	writel(reg_val, EPDC_CTRL_SET);

	/* EPDC_FORMAT: 2bit TFT, 4bit buffer pixel format P4N */
	reg_val = EPDC_FORMAT_TFT_PIXEL_FORMAT_2BIT |
		  EPDC_FORMAT_BUF_PIXEL_FORMAT_P4N |
		  ((0x0 << EPDC_FORMAT_DEFAULT_TFT_PIXEL_OFFSET) &
		   EPDC_FORMAT_DEFAULT_TFT_PIXEL_MASK);
	writel(reg_val, EPDC_FORMAT);

	/* EPDC_FIFOCTRL */
	reg_val = ((100 << EPDC_FIFOCTRL_FIFO_INIT_LEVEL_OFFSET) &
		   EPDC_FIFOCTRL_FIFO_INIT_LEVEL_MASK) |
		  ((200 << EPDC_FIFOCTRL_FIFO_H_LEVEL_OFFSET) &
		   EPDC_FIFOCTRL_FIFO_H_LEVEL_MASK) |
		  ((100 << EPDC_FIFOCTRL_FIFO_L_LEVEL_OFFSET) &
		   EPDC_FIFOCTRL_FIFO_L_LEVEL_MASK);
	writel(reg_val, EPDC_FIFOCTRL);

	epdc_set_temp(fb->temp_index);

	/* Screen resolution */
	reg_val = (PANEL_H << EPDC_RES_VERTICAL_OFFSET) | PANEL_W;
	writel(reg_val, EPDC_RES);

	/*
	 * EPDC_TCE_CTRL:
	 * VSCAN_HOLDOFF = 4, VCOM_MODE = manual, PIXELS_PER_SDCLK = 4
	 */
	reg_val = ((4 << EPDC_TCE_CTRL_VSCAN_HOLDOFF_OFFSET) &
		   EPDC_TCE_CTRL_VSCAN_HOLDOFF_MASK) |
		  EPDC_TCE_CTRL_PIXELS_PER_SDCLK_4;
	writel(reg_val, EPDC_TCE_CTRL);

	/* E60_V220_WJ margins: 17, 172, 4, 18; hsync 15, vsync 4 */
	epdc_set_horizontal_timing(17, 172, 15, 15);
	epdc_set_vertical_timing(4, 18, 4);

	/* EPDC_TCE_OE: sdoed 10/20, sdoez 10/20 */
	reg_val = ((10 << EPDC_TCE_OE_SDOED_WIDTH_OFFSET) &
		   EPDC_TCE_OE_SDOED_WIDTH_MASK) |
		  ((20 << EPDC_TCE_OE_SDOED_DLY_OFFSET) &
		   EPDC_TCE_OE_SDOED_DLY_MASK) |
		  ((10 << EPDC_TCE_OE_SDOEZ_WIDTH_OFFSET) &
		   EPDC_TCE_OE_SDOEZ_WIDTH_MASK) |
		  ((20 << EPDC_TCE_OE_SDOEZ_DLY_OFFSET) &
		   EPDC_TCE_OE_SDOEZ_DLY_MASK);
	writel(reg_val, EPDC_TCE_OE);

	writel(0x0, EPDC_TCE_TIMING1);

	reg_val = ((425 << EPDC_TCE_TIMING2_GDCLK_HP_OFFSET) &
		   EPDC_TCE_TIMING2_GDCLK_HP_MASK) |
		  ((20 << EPDC_TCE_TIMING2_GDSP_OFFSET_OFFSET) &
		   EPDC_TCE_TIMING2_GDSP_OFFSET_MASK);
	writel(reg_val, EPDC_TCE_TIMING2);

	reg_val = ((0 << EPDC_TCE_TIMING3_GDOE_OFFSET_OFFSET) &
		   EPDC_TCE_TIMING3_GDOE_OFFSET_MASK) |
		  ((17 << EPDC_TCE_TIMING3_GDCLK_OFFSET_OFFSET) &
		   EPDC_TCE_TIMING3_GDCLK_OFFSET_MASK);
	writel(reg_val, EPDC_TCE_TIMING3);

	/* EPDC_TCE_SDCFG: one CE, SDCLK_HOLD, SDSHR, FLIP_PIXELS */
	reg_val = EPDC_TCE_SDCFG_SDCLK_HOLD | EPDC_TCE_SDCFG_SDSHR |
		  ((1 << EPDC_TCE_SDCFG_NUM_CE_OFFSET) &
		   EPDC_TCE_SDCFG_NUM_CE_MASK) |
		  EPDC_TCE_SDCFG_SDDO_REFORMAT_FLIP_PIXELS |
		  ((PANEL_W << EPDC_TCE_SDCFG_PIXELS_PER_CE_OFFSET) &
		   EPDC_TCE_SDCFG_PIXELS_PER_CE_MASK);
	writel(reg_val, EPDC_TCE_SDCFG);

	writel(EPDC_TCE_SDCFG_GDRL, EPDC_TCE_GDCFG);

	reg_val = EPDC_TCE_POLARITY_SDLE_POL_ACTIVE_HIGH |
		  EPDC_TCE_POLARITY_SDOE_POL_ACTIVE_HIGH |
		  EPDC_TCE_POLARITY_GDOE_POL_ACTIVE_HIGH;
	writel(reg_val, EPDC_TCE_POLARITY);

	writel(EPDC_IRQ_TCE_UNDERRUN_IRQ, EPDC_IRQ_MASK);

	/* EPDC_GPIO: PWRCOM, PWRCTRL and BDR low */
	reg_val = readl(EPDC_GPIO) &
		  ~(EPDC_GPIO_PWRCOM | EPDC_GPIO_PWRCTRL_MASK |
		    EPDC_GPIO_BDR_MASK);
	writel(reg_val, EPDC_GPIO);
}

static void epdc_configure_clocks(struct epdc_fb *fb)
{
	unsigned long parent_rate = 800000000;
	u32 pll_rate, reg, div, i;
	u32 pix_rate;

	if (fb->pll_clk) {
		pll_rate = clk_get_rate(fb->pll_clk);
		if (pll_rate)
			parent_rate = pll_rate;
	}

	/* CCGR6: enable EPDC PIX (CG5) and EPDC AXI (CG8) gates */
	reg = readl(fb->ccm + 0x80);
	reg &= ~((0x3 << 10) | (0x3 << 16));
	reg |= (0x3 << 10) | (0x3 << 16);
	writel(reg, fb->ccm + 0x80);

	/* CLKSEQ_BYPASS: select pll1_sw (mux 2) for EPDC AXI and PIX */
	reg = readl(fb->ccm + 0x90);
	reg &= ~((0x3 << 4) | (0x3 << 12));
	reg |= (2 << 4) | (2 << 12);
	writel(reg, fb->ccm + 0x90);

	/* EPDC_AXI: 200 MHz, clock on + auto-slow divider (5) */
	div = DIV_ROUND_UP(parent_rate, 200000000);
	if (div < 1)
		div = 1;
	if (div > 63)
		div = 63;
	reg = readl(fb->ccm + 0xa8);
	reg &= ~0x3f;
	reg |= (div & 0x3f) | (0x3 << 30) | (1 << 9) | (5 << 6);
	writel(reg, fb->ccm + 0xa8);
	for (i = 0; i < 1000; i++) {
		if (!(readl(fb->ccm + 0x8c) & (1 << 4)))
			break;
		udelay(10);
	}

	/* EPDC_PIX: 32 MHz */
	div = DIV_ROUND_UP(parent_rate, 32000000);
	if (div < 1)
		div = 1;
	if (div > 8191)
		div = 8191;
	reg = readl(fb->ccm + 0xa0);
	reg &= ~((0x3 << 12) | 0xfff);
	reg |= (1 << 12) | (div & 0xfff) | (0x3 << 30);
	writel(reg, fb->ccm + 0xa0);
	for (i = 0; i < 1000; i++) {
		if (!(readl(fb->ccm + 0x8c) & (1 << 8)))
			break;
		udelay(10);
	}

	pix_rate = parent_rate / div;
	dev_info(fb->dev,
		 "EPDC clocks: pll1=%lu Hz, axi_div=%u, pix_div=%u (%u Hz)\n",
		 parent_rate, DIV_ROUND_UP(parent_rate, 200000000),
		 div, (unsigned int)pix_rate);
}

static int epdc_wait_lut(struct epdc_fb *fb, unsigned int lut,
			 unsigned int timeout_ms, const char *tag)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(timeout_ms);
	bool wb_seen = false, lut_seen = false;
	u32 irq = 0;

	while (time_before(jiffies, timeout)) {
		irq = readl(EPDC_IRQ);
		if (irq & EPDC_IRQ_WB)
			wb_seen = true;
		if (irq & (1u << lut))
			lut_seen = true;
		if (irq & EPDC_IRQ_TCE_UNDERRUN_IRQ) {
			dev_warn(fb->dev, "%s: TCE underrun\n", tag);
			writel(EPDC_IRQ_TCE_UNDERRUN_IRQ, EPDC_IRQ_CLEAR);
		}
		if (lut_seen && !epdc_is_lut_active(lut))
			break;
		usleep_range(1000, 2000);
	}

	if (!(irq & EPDC_IRQ_TCE_UNDERRUN_IRQ))
		irq = readl(EPDC_IRQ);
	if (irq & (1u << lut))
		lut_seen = true;

	writel((1u << lut) | EPDC_IRQ_WB | EPDC_IRQ_TCE_UNDERRUN_IRQ,
	       EPDC_IRQ_CLEAR);
	writel((1u << lut) | EPDC_IRQ_WB, EPDC_IRQ_MASK_CLEAR);

	if (!lut_seen) {
		dev_err(fb->dev,
			"%s timeout: irq=0x%x status=0x%x luts=0x%x wb=%d\n",
			tag, irq, readl(EPDC_STATUS), readl(EPDC_STATUS_LUTS),
			wb_seen);
		return -ETIMEDOUT;
	}
	return 0;
}

static int epdc_submit_update(struct epdc_fb *fb, dma_addr_t addr,
			      u32 left, u32 top, u32 width, u32 height,
			      u32 waveform_mode, u32 update_mode, bool use_fixed,
			      u8 fixed_pixel, unsigned int timeout_ms,
			      const char *tag)
{
	unsigned long start = jiffies;
	int ret;

	writel((1u << 0) | EPDC_IRQ_WB, EPDC_IRQ_MASK_SET);
	writel((1u << 0) | EPDC_IRQ_WB | EPDC_IRQ_TCE_UNDERRUN_IRQ,
	       EPDC_IRQ_CLEAR);

	writel(addr, EPDC_UPD_ADDR);
	writel((top << EPDC_UPD_CORD_YCORD_OFFSET) | left, EPDC_UPD_CORD);
	writel((height << EPDC_UPD_SIZE_HEIGHT_OFFSET) | width,
	       EPDC_UPD_SIZE);
	epdc_set_temp(fb->temp_index);

	epdc_submit_update_regs(0, waveform_mode, update_mode, use_fixed,
				fixed_pixel);

	ret = epdc_wait_lut(fb, 0, timeout_ms, tag);
	if (!ret)
		dev_dbg(fb->dev,
			"%s done in %u ms (wf=%u upd=%u %ux%u@%u,%u)\n",
			tag, jiffies_to_msecs(jiffies - start), waveform_mode,
			update_mode, width, height, left, top);
	return ret;
}

static void epdc_enable_ccm_gates(struct epdc_fb *fb)
{
	u32 reg;

	/*
	 * The generic i.MX5 clock driver registers CCGR6 CG5 as
	 * "ipu_di0_gate" (which i.MX50 does not have) and
	 * clk_disable_unused() clears it after late_initcall.  EPDC_PIX uses
	 * that same gate, so make sure both EPDC gates are enabled whenever
	 * the controller is powered up.
	 */
	reg = readl(fb->ccm + 0x80);
	reg &= ~((0x3 << 10) | (0x3 << 16));
	reg |= (0x3 << 10) | (0x3 << 16);
	writel(reg, fb->ccm + 0x80);
}

static int epdc_powerup(struct epdc_fb *fb)
{
	int ret;

	if (fb->powered)
		return 0;

	epdc_enable_ccm_gates(fb);
	writel(EPDC_CTRL_CLKGATE, EPDC_CTRL_CLEAR);

	ret = regulator_enable(fb->vposneg);
	if (ret) {
		dev_err(fb->dev, "failed to enable vposneg: %d\n", ret);
		writel(EPDC_CTRL_CLKGATE, EPDC_CTRL_SET);
		return ret;
	}

	ret = regulator_set_voltage(fb->vcom, EPDC_VCOM_UV, EPDC_VCOM_UV);
	if (ret)
		dev_warn(fb->dev, "failed to set VCOM %d uV: %d\n",
			 EPDC_VCOM_UV, ret);

	/* Enable VCOM output through EPDC_GPIO.PWRCOM (pin is EPDC muxed) */
	writel(readl(EPDC_GPIO) | EPDC_GPIO_PWRCOM, EPDC_GPIO);

	fb->powered = true;
	dev_dbg(fb->dev, "EPDC powerup (vposneg=on, vcom=%duV, gpio=0x%x)\n",
		EPDC_VCOM_UV, readl(EPDC_GPIO));
	return 0;
}

static void epdc_powerdown(struct epdc_fb *fb)
{
	if (!fb->powered)
		return;

	writel(readl(EPDC_GPIO) & ~EPDC_GPIO_PWRCOM, EPDC_GPIO);
	regulator_disable(fb->vposneg);
	writel(EPDC_CTRL_CLKGATE, EPDC_CTRL_SET);
	fb->powered = false;
	dev_dbg(fb->dev, "EPDC powerdown\n");
}

static int epdc_draw_mode0(struct epdc_fb *fb)
{
	int ret;

	writel(fb->wf_phys, EPDC_WVADDR);
	writel(fb->wb_phys, EPDC_WB_ADDR);

	ret = epdc_submit_update(fb, fb->upd_phys, 0, 0, PANEL_W, PANEL_H,
				 fb->wv_modes.mode_init, UPDATE_MODE_FULL,
				 true, 0, 5000, "mode0 init");
	if (ret)
		dev_err(fb->dev, "mode0 init failed: %d\n", ret);
	return ret;
}

static int epdc_hw_init(struct epdc_fb *fb)
{
	int ret;

	epdc_configure_clocks(fb);

	dev_info(fb->dev, "EPDC_VERSION=0x%08x CTRL=0x%08x\n",
		 readl(EPDC_VERSION), readl(EPDC_CTRL));

	epdc_init_settings(fb);
	writel(fb->wf_phys, EPDC_WVADDR);
	writel(fb->wb_phys, EPDC_WB_ADDR);

	ret = epdc_powerup(fb);
	if (ret)
		return ret;

	ret = epdc_draw_mode0(fb);
	epdc_powerdown(fb);
	if (ret)
		return ret;

	fb->hw_ready = true;
	return 0;
}

static int epdc_convert_framebuffer(struct epdc_fb *fb, u32 flags)
{
	struct fb_info *info = fb->info;
	u8 *src = (u8 *)info->screen_buffer + fb->fb_offset;
	u8 *dst = fb->upd_virt;
	bool invert = (info->var.grayscale == GRAYSCALE_8BIT_INVERTED);
	int x, y;

	if (flags & EPDC_FLAG_ENABLE_INVERSION)
		invert = !invert;
	if (flags & EPDC_FLAG_FORCE_MONOCHROME)
		dev_warn_ratelimited(fb->dev,
				     "FORCE_MONOCHROME not fully supported\n");
	if (flags & EPDC_FLAG_USE_ALT_BUFFER)
		dev_warn_ratelimited(fb->dev,
				     "alternate buffer update requested, using fb\n");

	/*
	 * Rotate the 600x800 framebuffer clockwise into the 800x600 native
	 * panel: panel_x = PANEL_W - 1 - fb_y, panel_y = fb_x.  The EPDC
	 * update buffer is stored row-major in panel coordinates.
	 */
	for (y = 0; y < FB_H; y++) {		/* framebuffer rows (fb_y) */
		const u8 *srow = src + y * FB_VIRT_W;
		int panel_x = PANEL_W - 1 - y;

		for (x = 0; x < FB_W; x++) {	/* framebuffer cols (fb_x) */
			int val = srow[x];

			if (invert)
				val = 255 - val;
			if (flags & EPDC_FLAG_FORCE_MONOCHROME)
				val = val < 128 ? 0 : 255;
			if ((flags & EPDC_FLAG_USE_CMAP) || fb->use_cmap)
				val = fb->lut_map[val & 0xff];
			dst[x * PANEL_W + panel_x] = val & 0xff;
		}
	}
	return 0;
}

static u32 epdc_map_waveform_mode(struct epdc_fb *fb, u32 mode)
{
	switch (mode) {
	case WAVEFORM_MODE_INIT:
		return fb->wv_modes.mode_init;
	case WAVEFORM_MODE_AUTO:
		/* Always use GC16 for automatic updates in this bring-up driver */
		return fb->wv_modes.mode_gc16;
	case WAVEFORM_MODE_DU:
		return fb->wv_modes.mode_du;
	case WAVEFORM_MODE_GC16:
		return fb->wv_modes.mode_gc16;
	case WAVEFORM_MODE_GC16_FAST:
		return fb->wv_modes.mode_gc16_fast;
	case WAVEFORM_MODE_A2:
		return fb->wv_modes.mode_a2;
	case WAVEFORM_MODE_GL16:
		return fb->wv_modes.mode_gl16;
	case WAVEFORM_MODE_GL16_FAST:
		return fb->wv_modes.mode_gl16_fast;
	case WAVEFORM_MODE_DU4:
		return fb->wv_modes.mode_du4;
	default:
		return fb->wv_modes.mode_gc16;
	}
}

static int epdc_update_full(struct epdc_fb *fb, u32 waveform_mode, u32 flags,
			    const char *tag)
{
	u32 mode;
	int ret;

	mutex_lock(&fb->lock);
	if (!fb->hw_ready) {
		ret = -EINVAL;
		goto out;
	}

	ret = epdc_powerup(fb);
	if (ret)
		goto out;

	epdc_convert_framebuffer(fb, flags);
	mode = epdc_map_waveform_mode(fb, waveform_mode);
	ret = epdc_submit_update(fb, fb->upd_phys, 0, 0, PANEL_W, PANEL_H,
				 mode, UPDATE_MODE_FULL, false, 0,
				 15000, tag);
	epdc_powerdown(fb);
out:
	mutex_unlock(&fb->lock);
	return ret;
}

static int epdc_fb_check_var(struct fb_var_screeninfo *var,
			     struct fb_info *info)
{
	if (!var->xres)
		var->xres = FB_W;
	if (!var->yres)
		var->yres = FB_H;

	if (var->xres_virtual < var->xoffset + var->xres)
		var->xres_virtual = var->xoffset + var->xres;
	if (var->yres_virtual < var->yoffset + var->yres)
		var->yres_virtual = var->yoffset + var->yres;

	if (var->bits_per_pixel != 8)
		return -EINVAL;

	var->red.offset = 0;
	var->red.length = 8;
	var->red.msb_right = 0;
	var->green.offset = 0;
	var->green.length = 8;
	var->green.msb_right = 0;
	var->blue.offset = 0;
	var->blue.length = 8;
	var->blue.msb_right = 0;
	var->transp.length = 0;
	var->transp.offset = 0;
	var->transp.msb_right = 0;

	switch (var->rotate) {
	case FB_ROTATE_UR:
	case FB_ROTATE_UD:
		var->xres = PANEL_W;
		var->yres = PANEL_H;
		break;
	case FB_ROTATE_CW:
	case FB_ROTATE_CCW:
		var->xres = PANEL_H;
		var->yres = PANEL_W;
		break;
	default:
		var->rotate = FB_ROTATE_CW;
		var->xres = PANEL_H;
		var->yres = PANEL_W;
		break;
	}

	var->xres_virtual = ALIGN(var->xres, 32);
	var->yres_virtual = ALIGN(var->yres, 128) * FB_NUM_SCREENS;
	var->height = -1;
	var->width = -1;
	return 0;
}

static int epdc_fb_set_fix(struct fb_info *info)
{
	info->fix.line_length = info->var.xres_virtual *
				info->var.bits_per_pixel / 8;
	info->fix.type = FB_TYPE_PACKED_PIXELS;
	info->fix.accel = FB_ACCEL_NONE;
	info->fix.visual = info->var.grayscale ? FB_VISUAL_STATIC_PSEUDOCOLOR :
						 FB_VISUAL_TRUECOLOR;
	info->fix.xpanstep = 0;
	info->fix.ypanstep = 0;
	info->fix.ywrapstep = 0;
	return 0;
}

static int epdc_fb_set_par(struct fb_info *info)
{
	struct epdc_fb *fb = info->par;

	fb->fb_offset = (info->var.yoffset * info->var.xres_virtual +
			 info->var.xoffset) * info->var.bits_per_pixel / 8;
	epdc_fb_set_fix(info);
	return 0;
}

static int epdc_fb_setcolreg(unsigned int regno, unsigned int red,
			     unsigned int green, unsigned int blue,
			     unsigned int transp, struct fb_info *info)
{
	return regno < 16 ? 0 : -EINVAL;
}

static int epdc_fb_setcmap(struct fb_cmap *cmap, struct fb_info *info)
{
	struct epdc_fb *fb = info->par;
	int len = min_t(int, cmap->len, 256);
	int i;

	for (i = 0; i < len; i++)
		fb->lut_map[cmap->start + i] = cmap->red[i] & 0xff;
	fb->use_cmap = false;
	return 0;
}

static int epdc_fb_pan_display(struct fb_var_screeninfo *var,
			       struct fb_info *info)
{
	struct epdc_fb *fb = info->par;
	u_int bottom;

	if (!var || var->xoffset != info->var.xoffset)
		return -EINVAL;
	bottom = var->yoffset + var->yres;
	if (!(var->vmode & FB_VMODE_YWRAP))
		bottom += 0;
	if (bottom > info->var.yres_virtual)
		return -EINVAL;

	fb->fb_offset = (var->yoffset * var->xres_virtual + var->xoffset) *
			var->bits_per_pixel / 8;
	info->var.yoffset = var->yoffset;
	info->var.xoffset = var->xoffset;
	return 0;
}

static int epdc_fb_blank(int blank, struct fb_info *info)
{
	struct epdc_fb *fb = info->par;

	if (blank == FB_BLANK_POWERDOWN) {
		mutex_lock(&fb->lock);
		epdc_powerdown(fb);
		mutex_unlock(&fb->lock);
	} else if (blank == FB_BLANK_UNBLANK) {
		mutex_lock(&fb->lock);
		epdc_powerup(fb);
		mutex_unlock(&fb->lock);
	}
	fb->blank = blank;
	return 0;
}

static int epdc_fb_mmap(struct fb_info *info, struct vm_area_struct *vma)
{
	return remap_vmalloc_range(vma, (void *)info->fix.smem_start,
				   vma->vm_pgoff);
}

static int epdc_fb_ioctl(struct fb_info *info, unsigned int cmd,
			 unsigned long arg)
{
	struct epdc_fb *fb = info->par;
	void __user *argp = (void __user *)arg;
	int ret = 0;

	switch (cmd) {
	case MXCFB_SET_WAVEFORM_MODES: {
		struct mxcfb_waveform_modes modes;

		if (copy_from_user(&modes, argp, sizeof(modes)))
			return -EFAULT;
		mutex_lock(&fb->lock);
		fb->wv_modes = modes;
		mutex_unlock(&fb->lock);
		return 0;
	}
	case MXCFB_SET_TEMPERATURE:
	case MXCFB_SET_AUTO_UPDATE_MODE:
	case MXCFB_SET_UPDATE_SCHEME:
	case MXCFB_CLEAR_UPDATE_QUEUE:
	case MXCFB_SET_RESUME:
		return 0;
	case MXCFB_GET_TEMPERATURE:
		return put_user(25, (int __user *)argp) ? -EFAULT : 0;
	case MXCFB_SET_PAUSE:
		fb->pause = 1;
		return 0;
	case MXCFB_GET_PAUSE:
		return put_user(fb->pause, (int __user *)argp) ? -EFAULT : 0;
	case MXCFB_SET_PWRDOWN_DELAY: {
		int delay;

		if (get_user(delay, (int __user *)argp))
			return -EFAULT;
		fb->pwrdown_delay = delay;
		return 0;
	}
	case MXCFB_GET_PWRDOWN_DELAY:
		return put_user(fb->pwrdown_delay, (int __user *)argp) ?
			-EFAULT : 0;
	case MXCFB_WAIT_FOR_UPDATE_COMPLETE:
	case MXCFB_WAIT_FOR_UPDATE_SUBMISSION:
		/* Updates are synchronous in this driver */
		return 0;
	case MXCFB_SEND_UPDATE: {
		struct mxcfb_update_data upd;

		if (copy_from_user(&upd, argp, sizeof(upd)))
			return -EFAULT;
		if (fb->pause)
			return -EPERM;

		dev_dbg(fb->dev,
			"SEND_UPDATE region=%u,%u %ux%u wf=%u upd=%u flags=0x%x marker=%u temp=%d\n",
			upd.update_region.left, upd.update_region.top,
			upd.update_region.width, upd.update_region.height,
			upd.waveform_mode, upd.update_mode, upd.flags,
			upd.update_marker, upd.temp);

		/* All updates are performed as full-screen updates for now */
		ret = epdc_update_full(fb, upd.waveform_mode, upd.flags,
				       "update");
		if (ret == 0) {
			upd.waveform_mode = epdc_map_waveform_mode(fb,
								  upd.waveform_mode);
			if (copy_to_user(argp, &upd, sizeof(upd)))
				return -EFAULT;
		}
		return ret;
	}
	default:
		return -ENOTTY;
	}
	return ret;
}

static void epdc_fb_destroy(struct fb_info *info);

static const struct fb_ops epdc_fb_ops = {
	.owner		= THIS_MODULE,
	.fb_read	= fb_sys_read,
	.fb_write	= fb_sys_write,
	.fb_check_var	= epdc_fb_check_var,
	.fb_set_par	= epdc_fb_set_par,
	.fb_setcolreg	= epdc_fb_setcolreg,
	.fb_setcmap	= epdc_fb_setcmap,
	.fb_blank	= epdc_fb_blank,
	.fb_pan_display	= epdc_fb_pan_display,
	.fb_ioctl	= epdc_fb_ioctl,
	.fb_mmap	= epdc_fb_mmap,
	.fb_fillrect	= sys_fillrect,
	.fb_copyarea	= sys_copyarea,
	.fb_imageblit	= sys_imageblit,
	.fb_destroy	= epdc_fb_destroy,
};

static void epdc_fb_destroy(struct fb_info *info)
{
	struct epdc_fb *fb = info->par;

	if (fb->powered)
		epdc_powerdown(fb);
	if (fb->upd_virt)
		dma_free_coherent(fb->dev, EPDC_MAX_PIX_SIZE, fb->upd_virt,
				  fb->upd_phys);
	if (fb->wb_virt)
		dma_free_coherent(fb->dev, EPDC_WB_SIZE, fb->wb_virt,
				  fb->wb_phys);
	if (fb->wf_virt)
		dma_free_coherent(fb->dev, fb->wf_size, fb->wf_virt, fb->wf_phys);
	if (fb->fb_mem)
		vfree(fb->fb_mem);
	fb_dealloc_cmap(&info->cmap);
	framebuffer_release(info);
}

static unsigned int epdc_temp_index_for(struct epdc_fb *fb, int temp_c)
{
	unsigned int i, index = 0;

	if (!fb->temp_entries)
		return 0;

	for (i = 0; i < fb->temp_entries - 1; i++) {
		if (temp_c >= fb->temp_bounds[i]) {
			index = i;
			if (temp_c < fb->temp_bounds[i + 1])
				break;
		}
	}
	if (index >= fb->temp_entries)
		index = fb->temp_entries - 1;
	return index;
}

static int epdc_load_waveform(struct epdc_fb *fb)
{
	const struct firmware *fw;
	const struct waveform_data_header *wdh;
	int ret;
	u32 trt_entries, data_offs;

	ret = request_firmware(&fw, EPDC_WAVEFORM_FW, fb->dev);
	if (ret) {
		dev_err(fb->dev, "request_firmware(%s) failed: %d\n",
			EPDC_WAVEFORM_FW, ret);
		return ret;
	}

	if (fw->size < sizeof(*wdh) + 2) {
		dev_err(fb->dev, "waveform firmware too small: %zu\n", fw->size);
		ret = -EINVAL;
		goto out;
	}

	wdh = (const struct waveform_data_header *)fw->data;
	trt_entries = wdh->trc + 1;
	data_offs = sizeof(*wdh) + trt_entries + 1;
	if (data_offs >= fw->size || trt_entries > sizeof(fb->temp_bounds)) {
		dev_err(fb->dev, "bad waveform header (trc=%u size=%zu)\n",
			wdh->trc, fw->size);
		ret = -EINVAL;
		goto out;
	}

	memcpy(fb->temp_bounds, fw->data + sizeof(*wdh), trt_entries);
	fb->temp_entries = trt_entries;
	fb->temp_index = epdc_temp_index_for(fb, 25);

	fb->wf_size = fw->size - data_offs;
	fb->wf_virt = dma_alloc_coherent(fb->dev, fb->wf_size, &fb->wf_phys,
					 GFP_KERNEL);
	if (!fb->wf_virt) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy(fb->wf_virt, fw->data + data_offs, fb->wf_size);

	dev_info(fb->dev,
		 "waveform loaded: fw %zu bytes, trc=%u mode_version=%u data %zu bytes temp_idx=%u phys=0x%pad\n",
		 fw->size, wdh->trc, ((const u8 *)fw->data)[0x10], fb->wf_size,
		 fb->temp_index, &fb->wf_phys);
	ret = 0;
out:
	release_firmware(fw);
	return ret;
}

static int epdc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *ccm_np;
	struct fb_info *info;
	struct epdc_fb *fb;
	int ret;

	info = framebuffer_alloc(sizeof(*fb), dev);
	if (!info)
		return -ENOMEM;
	fb = info->par;
	fb->dev = dev;
	fb->info = info;
	mutex_init(&fb->lock);
	fb->wv_modes = default_wv_modes;
	fb->blank = FB_BLANK_UNBLANK;
	fb->pwrdown_delay = -1;

	epdc_base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(epdc_base)) {
		ret = PTR_ERR(epdc_base);
		epdc_base = NULL;
		goto err_free;
	}

	ccm_np = of_find_compatible_node(NULL, NULL, "fsl,imx50-ccm");
	if (!ccm_np) {
		dev_err(dev, "failed to find CCM node\n");
		ret = -ENODEV;
		goto err_free;
	}
	fb->ccm = of_iomap(ccm_np, 0);
	of_node_put(ccm_np);
	if (!fb->ccm) {
		dev_err(dev, "failed to map CCM\n");
		ret = -ENOMEM;
		goto err_free;
	}

	fb->pll_clk = devm_clk_get_optional(dev, NULL);
	if (IS_ERR(fb->pll_clk)) {
		ret = PTR_ERR(fb->pll_clk);
		dev_err(dev, "failed to get reference clock: %d\n", ret);
		goto err_ccm;
	}

	fb->vposneg = devm_regulator_get(dev, "vposneg");
	if (IS_ERR(fb->vposneg)) {
		ret = dev_err_probe(dev, PTR_ERR(fb->vposneg),
				    "failed to get vposneg regulator\n");
		goto err_ccm;
	}
	fb->vcom = devm_regulator_get(dev, "vcom");
	if (IS_ERR(fb->vcom)) {
		ret = dev_err_probe(dev, PTR_ERR(fb->vcom),
				    "failed to get vcom regulator\n");
		goto err_ccm;
	}

	if (!dev->dma_mask)
		dev->dma_mask = &dev->coherent_dma_mask;
	dev->coherent_dma_mask = DMA_BIT_MASK(32);

	ret = epdc_load_waveform(fb);
	if (ret)
		goto err_ccm;

	fb->wb_virt = dma_alloc_coherent(dev, EPDC_WB_SIZE, &fb->wb_phys,
					 GFP_KERNEL);
	if (!fb->wb_virt) {
		ret = -ENOMEM;
		goto err_wf;
	}
	fb->upd_virt = dma_alloc_coherent(dev, EPDC_MAX_PIX_SIZE,
					  &fb->upd_phys, GFP_KERNEL);
	if (!fb->upd_virt) {
		ret = -ENOMEM;
		goto err_wb;
	}
	memset(fb->upd_virt, 0, EPDC_MAX_PIX_SIZE);

	fb->fb_mem = vmalloc_32_user(EPDC_MAP_SIZE);
	if (!fb->fb_mem) {
		ret = -ENOMEM;
		goto err_upd;
	}
	memset(fb->fb_mem, 0xff, EPDC_MAP_SIZE);

	info->screen_buffer = fb->fb_mem;
	info->screen_size = EPDC_MAP_SIZE;
	info->fbops = &epdc_fb_ops;
	info->flags = FBINFO_VIRTFB | FBINFO_HWACCEL_DISABLED;
	info->pseudo_palette = fb->pseudo_palette;
	for (ret = 0; ret < 256; ret++)
		fb->lut_map[ret] = ret;

	info->var.xres = FB_W;
	info->var.yres = FB_H;
	info->var.xres_virtual = FB_VIRT_W;
	info->var.yres_virtual = FB_VIRT_H;
	info->var.xoffset = 0;
	info->var.yoffset = 0;
	info->var.bits_per_pixel = 8;
	info->var.grayscale = GRAYSCALE_8BIT_INVERTED;
	info->var.rotate = FB_ROTATE_CW;
	info->var.red.offset = 0;
	info->var.red.length = 8;
	info->var.green.offset = 0;
	info->var.green.length = 8;
	info->var.blue.offset = 0;
	info->var.blue.length = 8;
	info->var.transp.length = 0;
	info->var.pixclock = 32000000;
	info->var.left_margin = 17;
	info->var.right_margin = 172;
	info->var.upper_margin = 4;
	info->var.lower_margin = 18;
	info->var.hsync_len = 15;
	info->var.vsync_len = 4;
	info->var.vmode = FB_VMODE_NONINTERLACED;
	info->var.activate = FB_ACTIVATE_NOW;

	strcpy(info->fix.id, DRIVER_NAME);
	info->fix.smem_start = (unsigned long)fb->fb_mem;
	info->fix.smem_len = EPDC_MAP_SIZE;
	info->fix.type = FB_TYPE_PACKED_PIXELS;
	info->fix.visual = FB_VISUAL_STATIC_PSEUDOCOLOR;
	info->fix.line_length = FB_VIRT_W;
	info->fix.accel = FB_ACCEL_NONE;
	info->fix.xpanstep = 0;
	info->fix.ypanstep = 0;
	info->fix.ywrapstep = 0;

	ret = fb_alloc_cmap(&info->cmap, 256, 0);
	if (ret)
		goto err_fb;

	ret = epdc_hw_init(fb);
	if (ret) {
		dev_err(dev, "EPDC hardware initialization failed: %d\n", ret);
		goto err_cmap;
	}

	ret = register_framebuffer(info);
	if (ret) {
		dev_err(dev, "register_framebuffer failed: %d\n", ret);
		goto err_cmap;
	}
	platform_set_drvdata(pdev, fb);

	dev_info(dev,
		 "registered fb0: %ux%u (virtual %ux%u), 8bpp, stride %u, map %u bytes\n",
		 info->var.xres, info->var.yres, info->var.xres_virtual,
		 info->var.yres_virtual, info->fix.line_length, EPDC_MAP_SIZE);

	/* Show a white screen (fb value 0 in INVERTED grayscale) */
	ret = epdc_update_full(fb, WAVEFORM_MODE_GC16, 0, "initial update");
	if (ret)
		dev_warn(dev, "initial display update failed: %d\n", ret);
	else
		dev_info(dev, "initial display update complete\n");

	return 0;

err_cmap:
	fb_dealloc_cmap(&info->cmap);
err_fb:
	vfree(fb->fb_mem);
err_upd:
	dma_free_coherent(dev, EPDC_MAX_PIX_SIZE, fb->upd_virt, fb->upd_phys);
err_wb:
	dma_free_coherent(dev, EPDC_WB_SIZE, fb->wb_virt, fb->wb_phys);
err_wf:
	dma_free_coherent(dev, fb->wf_size, fb->wf_virt, fb->wf_phys);
err_ccm:
	iounmap(fb->ccm);
err_free:
	framebuffer_release(info);
	return ret;
}

static void epdc_remove(struct platform_device *pdev)
{
	struct epdc_fb *fb = platform_get_drvdata(pdev);

	if (!fb)
		return;
	unregister_framebuffer(fb->info);
}

static const struct of_device_id epdc_of_match[] = {
	{ .compatible = "amazon,whitney-epdc" },
	{ }
};
MODULE_DEVICE_TABLE(of, epdc_of_match);

static struct platform_driver epdc_driver = {
	.probe = epdc_probe,
	.remove = epdc_remove,
	.driver = {
		.name = DRIVER_NAME,
		.of_match_table = epdc_of_match,
	},
};
module_platform_driver(epdc_driver);

MODULE_DESCRIPTION("Amazon Kindle Touch i.MX50 EPDC framebuffer driver");
MODULE_LICENSE("GPL");
