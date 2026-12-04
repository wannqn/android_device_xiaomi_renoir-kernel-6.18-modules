/* SPDX-License-Identifier: GPL-2.0 */
/*
 * mi_disp_k618.h: Xiaomi mi_disp extension hooks compiled into msm_drm
 * Adapted for Xiaomi Mi 11 Lite 5G (renoir / k9 panels) on Linux 6.18
 * from JiaqiLi404/android_kernel_618_for_sm8550 and renoir 5.4 mi_disp.
 */
#ifndef _MI_DISP_K618_H_
#define _MI_DISP_K618_H_

#include <linux/types.h>

struct backlight_device;
struct dsi_display;
struct dsi_panel;

/* Lifecycle: create/destroy /dev/mi_display/disp_feature + class + sysfs */
int  k618_mi_disp_init(void);
void k618_mi_disp_exit(void);

/* Bind a DSI display / backlight device to mi_display */
void k618_mi_disp_attach(struct dsi_display *display);
void k618_mi_disp_set_bl_dev(int disp_id, struct backlight_device *bd);

/* Panel lifecycle & state hooks (called from dsi_panel.c / dsi_display.c) */
void k618_mi_disp_panel_on(struct dsi_panel *panel);
void k618_mi_disp_panel_off(struct dsi_panel *panel);
void k618_mi_disp_splash(struct dsi_panel *panel);
void k618_mi_disp_bl(struct dsi_panel *panel, u32 bl_lvl);
void k618_mi_disp_timing_switch(struct dsi_panel *panel);
void k618_mi_disp_post_lp(struct dsi_panel *panel, int power_mode, int rc);
void k618_mi_disp_pre_nolp(struct dsi_panel *panel);
void k618_mi_disp_post_nolp(struct dsi_panel *panel, int rc);

/* Generic event notification */
void k618_mi_disp_event(int disp_id, u32 type, u32 len, u64 val);

/* Exposed by dsi_display.c: msm_drm.dsi_display0/1 boot command-line strings */
const char *k618_dsi_boot_param(int idx);

#endif /* _MI_DISP_K618_H_ */
