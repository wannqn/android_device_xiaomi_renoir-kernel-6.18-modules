// SPDX-License-Identifier: GPL-2.0
/*
 * mi_disp_k618.c: Xiaomi mi_disp extension compiled into msm_drm for Linux 6.18.
 *
 * Based on JiaqiLi404/android_kernel_618_for_sm8550 (k618_mi_disp.c / k618_midisp_v2.c)
 * and adapted for Xiaomi Mi 11 Lite 5G (renoir / k9 panels) using renoir 5.4 mi_disp
 * as reference.
 *
 * Provides:
 *  - Char device /dev/mi_display/disp_feature (ioctl ABI v1.0 + poll/read events)
 *  - Sysfs /sys/class/mi_display/disp-DSI-0/ (panel_info, wp_info, dynamic_fps,
 *    hw_vsync_info, brightness_clone, max_brightness_clone, doze_brightness,
 *    disp_param, disp_count, cell_id, flatmode_check, panel_build_id, mipi_rw, ...)
 *  - Renoir k9 DT command sets: dimmingon/off, hbm-on/off (with 0x51 patching),
 *    doze-hbm/lbm, nolp (with 0x51 patching), flat-mode-on/off, dc-on/off
 *  - Live dynamic_fps + MI_DISP_EVENT_FPS on 60/90 Hz timing switches
 *  - Panel-on dimming delayed work (mi,panel-on-dimming-delay)
 */
#define pr_fmt(fmt) "mi_disp: " fmt

#include <linux/atomic.h>
#include <linux/backlight.h>
#include <linux/cdev.h>
#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/pm_wakeup.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/thermal.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "dsi_display.h"
#include "dsi_panel.h"
#include "sde_kms.h"
#include "mi_disp_k618.h"

/* ---- Xiaomi mi_disp UAPI ABI (compatible with renoir 5.4 and newer 6.x HALs) ---- */

#define MI_DISP_PRIMARY   0
#define MI_DISP_SECONDARY 1
#define MI_DISP_MAX       2

#define MI_DISP_EVENT_POWER            0
#define MI_DISP_EVENT_BACKLIGHT        1
#define MI_DISP_EVENT_FOD              2
#define MI_DISP_EVENT_DOZE             3
#define MI_DISP_EVENT_FPS              4
#define MI_DISP_EVENT_BRIGHTNESS_CLONE 5
#define MI_DISP_EVENT_51_BRIGHTNESS    6
#define MI_DISP_EVENT_HBM              7
#define MI_DISP_EVENT_DC               8
#define MI_DISP_EVENT_MAX              32

#define DISP_FEATURE_DIMMING                    0
#define DISP_FEATURE_HBM                        1
#define DISP_FEATURE_HBM_FOD                    2
#define DISP_FEATURE_DOZE_BRIGHTNESS            3
#define DISP_FEATURE_FOD_CALIBRATION_BRIGHTNESS 4
#define DISP_FEATURE_FOD_CALIBRATION_HBM        5
#define DISP_FEATURE_FLAT_MODE                  6
#define DISP_FEATURE_CRC                        7
#define DISP_FEATURE_DC                         8
#define DISP_FEATURE_LOCAL_HBM                  9
#define DISP_FEATURE_SENSOR_LUX                 10
#define DISP_FEATURE_LOW_BRIGHTNESS_FOD         11
#define DISP_FEATURE_FP_STATUS                  12
#define DISP_FEATURE_FOLD_STATUS                13
#define DISP_FEATURE_NATURE_FLAT_MODE           14
#define DISP_FEATURE_SPR_RENDER                 15
#define DISP_FEATURE_AOD_TO_NORMAL              16
#define DISP_FEATURE_COLOR_INVERT               17
#define DISP_FEATURE_DC_BACKLIGHT               18
#define DISP_FEATURE_GIR                        19
#define DISP_FEATURE_DBI                        20
#define DISP_FEATURE_DDIC_ROUND_CORNER          21
#define DISP_FEATURE_HBM_BACKLIGHT              22
#define DISP_FEATURE_BACKLIGHT                  23
#define DISP_FEATURE_MAX                        48

#define DOZE_TO_NORMAL      0
#define DOZE_BRIGHTNESS_HBM 1
#define DOZE_BRIGHTNESS_LBM 2

#define MI_DISP_FEATURE_VERSION 0x0100 /* major 1, minor 0 */

struct disp_base {
	__u32 flag;
	__s32 disp_id;
};

struct disp_version {
	struct disp_base base;
	__u32 version;
};

struct disp_feature_req {
	struct disp_base base;
	__u32 feature_id;
	__s32 feature_val;
	__u32 tx_len;
	__u64 tx_ptr;
	__u32 rx_len;
	__u64 rx_ptr;
};

struct disp_doze_brightness_req {
	struct disp_base base;
	__u32 doze_brightness;
};

struct disp_local_hbm_req {
	struct disp_base base;
	__u32 local_hbm_value;
};

struct disp_brightness_req {
	struct disp_base base;
	__u32 brightness;
	__u32 brightness_clone;
};

struct disp_panel_info {
	struct disp_base base;
	__u32 info_len;
	char __user *info;
};

struct disp_wp_info {
	struct disp_base base;
	__u32 info_len;
	char __user *info;
};

/*
 * 12 bytes on renoir 5.4, 28 bytes on newer Xiaomi HALs. Because k618_ioctl()
 * dispatches by _IOC_NR(cmd) and copies _IOC_SIZE(cmd) bytes, writing only
 * r->fps serves both ABI sizes cleanly.
 */
struct disp_fps_info {
	struct disp_base base;
	__u32 fps;
	__u32 reserved[4];
};

struct disp_event_req {
	struct disp_base base;
	__u32 type;
};

struct disp_event {
	__s32 disp_id;
	__u32 type;
	__u32 length;
};

struct disp_event_resp {
	struct disp_event base;
	__u8 data[];
};

struct disp_dsi_cmd_req {
	struct disp_base base;
	__u8  tx_state;
	__u32 tx_len;
	__u64 tx_ptr;
	__u8  rx_state;
	__u32 rx_len;
	__u64 rx_ptr;
};

#define MI_DISP_IOCTL_VERSION             _IOR('D', 0x00, struct disp_version)
#define MI_DISP_IOCTL_SET_FEATURE        _IOWR('D', 0x01, struct disp_feature_req)
#define MI_DISP_IOCTL_SET_DOZE_BRIGHTNESS _IOW('D', 0x02, struct disp_doze_brightness_req)
#define MI_DISP_IOCTL_GET_DOZE_BRIGHTNESS _IOR('D', 0x03, struct disp_doze_brightness_req)
#define MI_DISP_IOCTL_GET_PANEL_INFO     _IOWR('D', 0x04, struct disp_panel_info)
#define MI_DISP_IOCTL_GET_WP_INFO        _IOWR('D', 0x05, struct disp_wp_info)
#define MI_DISP_IOCTL_GET_FPS             _IOR('D', 0x06, struct disp_fps_info)
#define MI_DISP_IOCTL_REGISTER_EVENT      _IOW('D', 0x07, struct disp_event_req)
#define MI_DISP_IOCTL_DEREGISTER_EVENT    _IOW('D', 0x08, struct disp_event_req)
#define MI_DISP_IOCTL_WRITE_DSI_CMD       _IOW('D', 0x09, struct disp_dsi_cmd_req)
#define MI_DISP_IOCTL_READ_DSI_CMD       _IOWR('D', 0x0A, struct disp_dsi_cmd_req)
#define MI_DISP_IOCTL_GET_BRIGHTNESS      _IOR('D', 0x0B, struct disp_brightness_req)
#define MI_DISP_IOCTL_GET_FEATURE        _IOWR('D', 0x0C, struct disp_feature_req)
#define MI_DISP_IOCTL_SET_LOCAL_HBM       _IOW('D', 0x0E, struct disp_local_hbm_req)

#define MI_DISP_IOCTL_NR_MAX 0x13

/* ---- Module parameters (bootloader passes msm_drm.oled_wp=...) ---- */

static char oled_wp[64];
module_param_string(oled_wp, oled_wp, sizeof(oled_wp), 0444);

static char sec_oled_wp[64];
module_param_string(sec_oled_wp, sec_oled_wp, sizeof(sec_oled_wp), 0444);

static char panel_name_override[128];
module_param_string(mi_panel_name, panel_name_override, sizeof(panel_name_override), 0444);

static uint max_brightness_clone_override;
module_param_named(max_brightness_clone, max_brightness_clone_override, uint, 0444);

static uint owner_uid = 1000; /* system */
module_param(owner_uid, uint, 0444);

static uint owner_gid = 1000; /* system */
module_param(owner_gid, uint, 0444);

static bool ic_dimming = true;
module_param(ic_dimming, bool, 0644);

static bool doze_cmd = true;
module_param(doze_cmd, bool, 0644);

/* ---- Per-panel DT configuration and runtime state ---- */

struct k618_panel_cfg {
	bool parsed;
	u64 panel_id;
	u32 max_brightness_clone;
	u32 dimming_delay_ms;
	bool hbm_51_ctl_flag;
	s32 hbm_on_51_index;
	s32 hbm_off_51_index;
	u32 hbm_bl_min_level;
	u32 hbm_bl_max_level;
	u32 dc_type;
	bool bl_nolp_enable;
	s32 bl_nolp_index;

	bool dimming_blocked;
	u32 applied_doze;
	u32 last_bl;
	u32 last_no_zero_bl;
	u32 cur_fps;
};

struct k618_disp_stats {
	bool active;
	u64 active_since_jiffies;
	u64 active_jiffies;
	u32 fps60_times;
	u32 fps90_times;
	u32 fps120_times;
	u32 hbm_times;
	u64 bl_level_integral;
};

struct k618_client {
	struct list_head link;
	wait_queue_head_t event_wait;
	unsigned long evbit[MI_DISP_MAX][BITS_TO_LONGS(MI_DISP_EVENT_MAX)];
	struct list_head event_list;
	struct mutex event_lock;
	u32 event_space;
};

struct k618_pending {
	struct list_head link;
	struct disp_event_resp event; /* followed in-place by payload bytes */
};

struct k618_mi {
	dev_t dev_id;
	struct cdev cdev;
	struct class *class;
	struct device *pdev;              /* /dev/mi_display/disp_feature */
	struct device *ddev[MI_DISP_MAX]; /* /sys/class/mi_display/disp-DSI-<n> */
	struct dsi_display *disp[MI_DISP_MAX];
	struct wakeup_source *ws;
	spinlock_t ws_lock;
	int ws_ref;
	struct backlight_device *bl_dev[MI_DISP_MAX];
	struct thermal_cooling_device *bl_cdev;
	u32 thermal_bl_state;
	struct list_head client_list;
	spinlock_t client_lock;
	spinlock_t stats_lock;
	atomic_t clone_subs;
	struct delayed_work dimming_work[MI_DISP_MAX];
	struct k618_panel_cfg cfg[MI_DISP_MAX];
	struct k618_disp_stats stats[MI_DISP_MAX];
	u32 brightness_clone[MI_DISP_MAX];
	u32 real_brightness_clone[MI_DISP_MAX];
	bool clone_written[MI_DISP_MAX];
	u32 doze_brightness[MI_DISP_MAX];
	int feature_val[MI_DISP_MAX][DISP_FEATURE_MAX];
};

static struct k618_mi *g_mi;

static inline bool disp_ok(int id)
{
	return id >= 0 && id < MI_DISP_MAX;
}

static inline bool k618_disp_suspended(struct dsi_display *d)
{
	struct msm_kms *kms;

	if (!d || !d->drm_dev)
		return true;
	kms = ddev_to_msm_kms(d->drm_dev);
	if (!kms)
		return true;
	return READ_ONCE(to_sde_kms(kms)->suspend_block) ||
	       sde_kms_is_suspend_state(d->drm_dev);
}

static inline void k618_ws_get(struct k618_mi *mi)
{
	unsigned long flags;

	if (!mi || !mi->ws)
		return;
	spin_lock_irqsave(&mi->ws_lock, flags);
	if (++mi->ws_ref == 1)
		__pm_stay_awake(mi->ws);
	spin_unlock_irqrestore(&mi->ws_lock, flags);
}

static inline void k618_ws_put(struct k618_mi *mi)
{
	unsigned long flags;

	if (!mi || !mi->ws)
		return;
	spin_lock_irqsave(&mi->ws_lock, flags);
	if (mi->ws_ref > 0 && --mi->ws_ref == 0)
		__pm_relax(mi->ws);
	spin_unlock_irqrestore(&mi->ws_lock, flags);
}

static int k618_disp_id_of(struct dsi_display *d)
{
	if (d && d->display_type && !strcmp(d->display_type, "secondary"))
		return MI_DISP_SECONDARY;
	return MI_DISP_PRIMARY;
}

static int k618_panel_id_of(struct dsi_panel *panel)
{
	struct dsi_display *d;

	if (!panel || !panel->host)
		return MI_DISP_PRIMARY;
	d = container_of(panel->host, struct dsi_display, host);
	return k618_disp_id_of(d);
}

static const char *k618_feature_name(u32 fid)
{
	switch (fid) {
	case DISP_FEATURE_DIMMING:                    return "dimming";
	case DISP_FEATURE_HBM:                        return "hbm";
	case DISP_FEATURE_HBM_FOD:                    return "hbm_fod";
	case DISP_FEATURE_DOZE_BRIGHTNESS:            return "doze_brightness";
	case DISP_FEATURE_FOD_CALIBRATION_BRIGHTNESS: return "fod_calibration_brightness";
	case DISP_FEATURE_FOD_CALIBRATION_HBM:        return "fod_calibration_hbm";
	case DISP_FEATURE_FLAT_MODE:                  return "flat_mode";
	case DISP_FEATURE_CRC:                        return "crc";
	case DISP_FEATURE_DC:                         return "dc_mode";
	case DISP_FEATURE_LOCAL_HBM:                  return "local_hbm";
	case DISP_FEATURE_SENSOR_LUX:                 return "sensor_lux";
	case DISP_FEATURE_LOW_BRIGHTNESS_FOD:         return "low_brightness_fod";
	case DISP_FEATURE_FP_STATUS:                  return "fp_status";
	case DISP_FEATURE_FOLD_STATUS:                return "fold_status";
	case DISP_FEATURE_NATURE_FLAT_MODE:           return "nature_flat_mode";
	case DISP_FEATURE_SPR_RENDER:                 return "spr_render";
	case DISP_FEATURE_AOD_TO_NORMAL:              return "aod_to_normal";
	case DISP_FEATURE_COLOR_INVERT:               return "color_invert";
	case DISP_FEATURE_DC_BACKLIGHT:               return "dc_backlight";
	case DISP_FEATURE_GIR:                        return "gir";
	case DISP_FEATURE_DBI:                        return "dbi";
	case DISP_FEATURE_DDIC_ROUND_CORNER:          return "ddic_round_corner";
	case DISP_FEATURE_HBM_BACKLIGHT:              return "hbm_backlight_level";
	case DISP_FEATURE_BACKLIGHT:                  return "backlight";
	default:                                      return "unknown";
	}
}

/* ---- Parse renoir k9 panel DT properties once ---- */

static void k618_parse_panel(int id, struct dsi_panel *panel)
{
	struct k618_panel_cfg *cfg;
	struct device_node *np;
	u32 tmp;

	if (!g_mi || !disp_ok(id) || !panel)
		return;
	cfg = &g_mi->cfg[id];
	if (cfg->parsed)
		return;

	cfg->max_brightness_clone = panel->bl_config.bl_max_level ?
		panel->bl_config.bl_max_level : 2047;
	cfg->dimming_delay_ms = 120;
	cfg->hbm_on_51_index = -1;
	cfg->hbm_off_51_index = -1;
	cfg->hbm_bl_min_level = 1;
	cfg->hbm_bl_max_level = cfg->max_brightness_clone;
	cfg->dc_type = 0;
	cfg->bl_nolp_index = -1;

	np = panel->panel_of_node;
	if (np) {
		of_property_read_u64(np, "mi,panel-id", &cfg->panel_id);
		of_property_read_u32(np, "mi,max-brightness-clone",
				     &cfg->max_brightness_clone);
		of_property_read_u32(np, "mi,panel-on-dimming-delay",
				     &cfg->dimming_delay_ms);
		cfg->hbm_51_ctl_flag = of_property_read_bool(np, "mi,hbm-51-ctl-flag");
		if (!of_property_read_u32(np, "mi,hbm-on-51-index", &tmp))
			cfg->hbm_on_51_index = (s32)tmp;
		if (!of_property_read_u32(np, "mi,hbm-off-51-index", &tmp))
			cfg->hbm_off_51_index = (s32)tmp;
		of_property_read_u32(np, "mi,hbm-bl-min-level", &cfg->hbm_bl_min_level);
		of_property_read_u32(np, "mi,hbm-bl-max-level", &cfg->hbm_bl_max_level);
		of_property_read_u32(np, "mi,mdss-dsi-panel-dc-type", &cfg->dc_type);
		cfg->bl_nolp_enable = of_property_read_bool(np,
				"mi,mdss-dsi-panel-bl-nolp-enable");
		if (!of_property_read_u32(np, "mi,mdss-dsi-panel-bl-nolp-index", &tmp))
			cfg->bl_nolp_index = (s32)tmp;
	}

	if (panel->cur_mode)
		cfg->cur_fps = panel->cur_mode->timing.refresh_rate;
	cfg->parsed = true;

	pr_info("disp%d parsed: panel_id=0x%llx max_clone=%u dim_delay=%ums hbm51=%d(on=%d,off=%d) nolp51=%d(idx=%d) dc_type=%u\n",
		id, cfg->panel_id, cfg->max_brightness_clone, cfg->dimming_delay_ms,
		cfg->hbm_51_ctl_flag, cfg->hbm_on_51_index, cfg->hbm_off_51_index,
		cfg->bl_nolp_enable, cfg->bl_nolp_index, cfg->dc_type);
}

/* ---- Event delivery ---- */

static void k618_notify(int disp_id, u32 type, u32 len, const void *payload)
{
	struct k618_mi *mi = g_mi;
	struct k618_client *c;
	unsigned long flags;

	if (!mi || !disp_ok(disp_id) || type >= MI_DISP_EVENT_MAX || !len || !payload)
		return;

	spin_lock_irqsave(&mi->client_lock, flags);
	list_for_each_entry(c, &mi->client_list, link) {
		struct k618_pending *n;
		u32 total = sizeof(struct disp_event_resp) + len;

		if (!test_bit(type, c->evbit[disp_id]))
			continue;
		if (c->event_space < sizeof(*n) + len)
			continue;
		n = kzalloc(sizeof(*n) + len, GFP_ATOMIC);
		if (!n)
			continue;
		n->event.base.disp_id = disp_id;
		n->event.base.type = type;
		n->event.base.length = total;
		memcpy(n->event.data, payload, len);
		c->event_space -= total;
		list_add_tail(&n->link, &c->event_list);
		wake_up_interruptible(&c->event_wait);
	}
	spin_unlock_irqrestore(&mi->client_lock, flags);
}

static void k618_notify_u32(int disp_id, u32 type, u32 val)
{
	k618_notify(disp_id, type, sizeof(val), &val);
}

void k618_mi_disp_event(int disp_id, u32 type, u32 len, u64 val)
{
	k618_notify(disp_id, type, len, &val);
}

/* ---- Live helpers (FPS, panel_name, wp_info, max_clone, 0x51 patching) ---- */

static u32 k618_get_live_fps(int id)
{
	struct dsi_display *d;
	u32 fps = 0;

	if (!g_mi || !disp_ok(id))
		return 60;
	d = g_mi->disp[id];
	if (d && d->panel && d->panel->cur_mode)
		fps = d->panel->cur_mode->timing.refresh_rate;
	if (!fps)
		fps = g_mi->cfg[id].cur_fps;
	return fps ? fps : 60;
}

static u32 k618_max_clone(int id)
{
	struct dsi_display *d;

	if (max_brightness_clone_override)
		return max_brightness_clone_override;
	if (!g_mi || !disp_ok(id))
		return 2047;
	if (g_mi->cfg[id].parsed && g_mi->cfg[id].max_brightness_clone)
		return g_mi->cfg[id].max_brightness_clone;
	d = g_mi->disp[id];
	if (d && d->panel) {
		k618_parse_panel(id, d->panel);
		if (g_mi->cfg[id].max_brightness_clone)
			return g_mi->cfg[id].max_brightness_clone;
	}
	if (g_mi->bl_dev[id] && g_mi->bl_dev[id]->props.max_brightness)
		return g_mi->bl_dev[id]->props.max_brightness;
	return 2047;
}

static const char *k618_panel_name(int id, char *buf, size_t len)
{
	struct dsi_display *d = g_mi && disp_ok(id) ? g_mi->disp[id] : NULL;
	const char *s, *c;
	char *e;

	if (panel_name_override[0])
		return panel_name_override;
	if (!disp_ok(id))
		return "null";

	s = k618_dsi_boot_param(id);
	c = s ? strrchr(s, ',') : NULL;
	if (c && c[1]) {
		strscpy(buf, c + 1, len);
		e = strrchr(buf, ':');
		if (e)
			*e = '\0';
		return buf;
	}
	if (d && d->panel && d->panel->panel_of_node) {
		s = d->panel->panel_of_node->full_name;
		c = strrchr(s, ',');
		strscpy(buf, c && c[1] ? c + 1 : s, len);
		return buf;
	}
	return "null";
}

static int k618_wp(int id, char *out, size_t size)
{
	const char *s = (id == MI_DISP_SECONDARY) ? sec_oled_wp : oled_wp;

	if (s[0])
		return scnprintf(out, size, "%s\n", s);
	return scnprintf(out, size, "00000000\n");
}

/* Patch 2-byte big-endian DBV into a 0x51 DCS packet (panel_lock held). */
static void k618_patch_cmd_51(struct dsi_panel *panel, enum dsi_cmd_set_type type,
			      s32 index, u32 bl_lvl)
{
	struct dsi_display_mode_priv_info *priv_info;
	struct dsi_cmd_desc *cmds;
	int idx;
	u32 count;
	u8 *tx_buf;

	if (!panel || !panel->cur_mode || !panel->cur_mode->priv_info || index < 0)
		return;

	idx = dsi_cmd_type_to_index(type);
	if (idx < 0 || idx >= DSI_CMD_SET_TOTAL_SIZE)
		return;

	priv_info = panel->cur_mode->priv_info;
	cmds = priv_info->cmd_sets[idx].cmds;
	count = priv_info->cmd_sets[idx].count;
	if (!cmds || (u32)index >= count)
		return;

	tx_buf = (u8 *)cmds[index].msg.tx_buf;
	if (tx_buf && cmds[index].msg.tx_len >= 3 && tx_buf[0] == 0x51) {
		tx_buf[1] = (bl_lvl >> 8) & 0x0f;
		tx_buf[2] = bl_lvl & 0xff;
	}
}

/* ---- Stats tracking ---- */

static void k618_stats_active(int id, bool on)
{
	struct k618_disp_stats *st;
	unsigned long flags;
	u64 now = get_jiffies_64();

	if (!g_mi || !disp_ok(id))
		return;
	st = &g_mi->stats[id];
	spin_lock_irqsave(&g_mi->stats_lock, flags);
	if (on && !st->active) {
		st->active = true;
		st->active_since_jiffies = now;
	} else if (!on && st->active) {
		st->active_jiffies += now - st->active_since_jiffies;
		st->active = false;
	}
	spin_unlock_irqrestore(&g_mi->stats_lock, flags);
}

static void k618_stats_fps(int id, u32 fps)
{
	unsigned long flags;

	if (!g_mi || !disp_ok(id))
		return;
	spin_lock_irqsave(&g_mi->stats_lock, flags);
	if (fps == 60)
		g_mi->stats[id].fps60_times++;
	else if (fps == 90)
		g_mi->stats[id].fps90_times++;
	else if (fps == 120)
		g_mi->stats[id].fps120_times++;
	spin_unlock_irqrestore(&g_mi->stats_lock, flags);
}

/* ---- Display feature / doze commands ---- */

static int k618_set_doze_locked(struct dsi_panel *p, int id, u32 val)
{
	struct k618_panel_cfg *cfg = &g_mi->cfg[id];
	int rc = 0;

	if (!doze_cmd || !p->panel_initialized)
		return 0;

	if (val == DOZE_BRIGHTNESS_HBM || val == DOZE_BRIGHTNESS_LBM) {
		if (p->power_mode == SDE_MODE_DPMS_LP1 ||
		    p->power_mode == SDE_MODE_DPMS_LP2) {
			cancel_delayed_work(&g_mi->dimming_work[id]);
			if (cfg->applied_doze != val) {
				enum dsi_cmd_set_type cmd = (val == DOZE_BRIGHTNESS_HBM) ?
					DSI_CMD_SET_MI_DOZE_HBM : DSI_CMD_SET_MI_DOZE_LBM;
				rc = dsi_panel_tx_cmd_set(p, cmd, false);
				if (!rc)
					cfg->applied_doze = val;
			}
			cfg->dimming_blocked = true;
		}
	} else if (val == DOZE_TO_NORMAL) {
		if ((p->power_mode == SDE_MODE_DPMS_LP1 ||
		     p->power_mode == SDE_MODE_DPMS_LP2) &&
		    cfg->applied_doze != DOZE_TO_NORMAL) {
			if (cfg->bl_nolp_enable && cfg->bl_nolp_index >= 0) {
				u32 bl = cfg->last_no_zero_bl ?
					cfg->last_no_zero_bl : cfg->last_bl;
				if (bl)
					k618_patch_cmd_51(p, DSI_CMD_SET_NOLP,
							  cfg->bl_nolp_index, bl);
			}
			rc = dsi_panel_tx_cmd_set(p, DSI_CMD_SET_NOLP, false);
			if (!rc)
				cfg->applied_doze = DOZE_TO_NORMAL;
		}
		cfg->dimming_blocked = false;
	}
	return rc;
}

static int k618_set_doze(int disp_id, u32 val)
{
	struct k618_mi *mi = g_mi;
	struct dsi_display *d;
	int rc = 0;

	if (!mi || !disp_ok(disp_id) || val > DOZE_BRIGHTNESS_LBM)
		return -EINVAL;

	d = mi->disp[disp_id];
	if (d && d->panel) {
		k618_ws_get(mi);
		mutex_lock(&d->display_lock);
		mutex_lock(&d->panel->panel_lock);
		if (k618_disp_suspended(d)) {
			rc = -EBUSY;
		} else {
			mi->doze_brightness[disp_id] = val;
			mi->feature_val[disp_id][DISP_FEATURE_DOZE_BRIGHTNESS] = val;
			k618_parse_panel(disp_id, d->panel);
			rc = k618_set_doze_locked(d->panel, disp_id, val);
		}
		mutex_unlock(&d->panel->panel_lock);
		mutex_unlock(&d->display_lock);
		k618_ws_put(mi);
		if (rc == -EBUSY)
			return rc;
	} else {
		mi->doze_brightness[disp_id] = val;
		mi->feature_val[disp_id][DISP_FEATURE_DOZE_BRIGHTNESS] = val;
	}
	k618_notify_u32(disp_id, MI_DISP_EVENT_DOZE, val);
	return rc;
}

static int k618_set_feature(int disp_id, u32 feature_id, int val)
{
	struct k618_mi *mi = g_mi;
	struct dsi_display *d;
	struct dsi_panel *p;
	struct k618_panel_cfg *cfg;
	unsigned long flags;
	int rc = 0;

	if (!mi || !disp_ok(disp_id) || feature_id >= DISP_FEATURE_MAX)
		return -EINVAL;

	if (feature_id == DISP_FEATURE_DOZE_BRIGHTNESS)
		return k618_set_doze(disp_id, (u32)val);

	d = mi->disp[disp_id];
	if (!d || !d->panel) {
		mi->feature_val[disp_id][feature_id] = val;
		return 0;
	}
	p = d->panel;
	cfg = &mi->cfg[disp_id];

	k618_ws_get(mi);
	mutex_lock(&d->display_lock);
	mutex_lock(&p->panel_lock);
	k618_parse_panel(disp_id, p);

	if ((!p->panel_initialized || k618_disp_suspended(d)) &&
	    feature_id != DISP_FEATURE_SENSOR_LUX &&
	    feature_id != DISP_FEATURE_LOW_BRIGHTNESS_FOD &&
	    feature_id != DISP_FEATURE_FP_STATUS &&
	    feature_id != DISP_FEATURE_FOLD_STATUS) {
		mi->feature_val[disp_id][feature_id] = val;
		mutex_unlock(&p->panel_lock);
		mutex_unlock(&d->display_lock);
		k618_ws_put(mi);
		return 0;
	}

	switch (feature_id) {
	case DISP_FEATURE_DIMMING:
		if (ic_dimming && !cfg->dimming_blocked &&
		    p->power_mode != SDE_MODE_DPMS_LP1 &&
		    p->power_mode != SDE_MODE_DPMS_LP2) {
			rc = dsi_panel_tx_cmd_set(p,
				val ? DSI_CMD_SET_MI_DIMMINGON : DSI_CMD_SET_MI_DIMMINGOFF,
				false);
		}
		break;
	case DISP_FEATURE_HBM:
		if (mi->doze_brightness[disp_id] != DOZE_TO_NORMAL)
			break;
		if (val) {
			rc = dsi_panel_tx_cmd_set(p, DSI_CMD_SET_MI_HBM_ON, false);
			cfg->dimming_blocked = true;
			spin_lock_irqsave(&mi->stats_lock, flags);
			mi->stats[disp_id].hbm_times++;
			spin_unlock_irqrestore(&mi->stats_lock, flags);
		} else {
			if (cfg->hbm_51_ctl_flag && cfg->hbm_off_51_index >= 0)
				k618_patch_cmd_51(p, DSI_CMD_SET_MI_HBM_OFF,
						  cfg->hbm_off_51_index, cfg->last_bl);
			rc = dsi_panel_tx_cmd_set(p, DSI_CMD_SET_MI_HBM_OFF, false);
			cfg->dimming_blocked = false;
		}
		k618_notify_u32(disp_id, MI_DISP_EVENT_HBM, val ? 1 : 0);
		break;
	case DISP_FEATURE_HBM_BACKLIGHT:
		if (cfg->hbm_51_ctl_flag && cfg->hbm_on_51_index >= 0 &&
		    val >= (int)cfg->hbm_bl_min_level &&
		    val <= (int)cfg->hbm_bl_max_level) {
			k618_patch_cmd_51(p, DSI_CMD_SET_MI_HBM_ON,
					  cfg->hbm_on_51_index, (u32)val);
			rc = dsi_panel_tx_cmd_set(p, DSI_CMD_SET_MI_HBM_ON, false);
		}
		break;
	case DISP_FEATURE_FLAT_MODE:
		rc = dsi_panel_tx_cmd_set(p,
			val == 1 ? DSI_CMD_SET_MI_FLAT_MODE_ON : DSI_CMD_SET_MI_FLAT_MODE_OFF,
			false);
		break;
	case DISP_FEATURE_DC:
		if (cfg->dc_type == 0) {
			rc = dsi_panel_tx_cmd_set(p,
				val ? DSI_CMD_SET_MI_DC_ON : DSI_CMD_SET_MI_DC_OFF,
				false);
		}
		k618_notify_u32(disp_id, MI_DISP_EVENT_DC, val ? 1 : 0);
		break;
	case DISP_FEATURE_AOD_TO_NORMAL:
		if (val)
			rc = k618_set_doze_locked(p, disp_id, DOZE_TO_NORMAL);
		break;
	default:
		/* Accept and store other feature IDs cleanly */
		break;
	}

	mi->feature_val[disp_id][feature_id] = val;
	mutex_unlock(&p->panel_lock);
	mutex_unlock(&d->display_lock);
	k618_ws_put(mi);
	pr_debug("disp%d feature %u (%s) = %d (rc=%d)\n",
		 disp_id, feature_id, k618_feature_name(feature_id), val, rc);
	return rc;
}

/* ---- Brightness clone (emits event; falls back to direct backlight if no HAL subscriber) ---- */

static void k618_clone_fallback(int disp_id, u32 clone)
{
	struct k618_mi *mi = g_mi;
	struct dsi_display *d;
	struct backlight_device *bd;
	u32 max_clone = k618_max_clone(disp_id);
	unsigned long level;
	bool active = false;

	if (!mi || atomic_read(&mi->clone_subs) || !max_clone)
		return;

	d = mi->disp[disp_id];
	bd = mi->bl_dev[disp_id];
	if (!d || !bd)
		return;

	k618_ws_get(mi);

	mutex_lock(&d->display_lock);
	if (d->panel) {
		mutex_lock(&d->panel->panel_lock);
		active = !k618_disp_suspended(d) &&
			 d->panel->panel_initialized &&
			 d->panel->power_mode == SDE_MODE_DPMS_ON;
		mutex_unlock(&d->panel->panel_lock);
	}
	mutex_unlock(&d->display_lock);

	if (active) {
		if (max_clone == bd->props.max_brightness)
			level = min_t(unsigned long, clone, bd->props.max_brightness);
		else
			level = mult_frac((unsigned long)min(clone, max_clone),
					  bd->props.max_brightness, max_clone);
		backlight_device_set_brightness(bd, level);
	}

	k618_ws_put(mi);
}

static void k618_apply_clone(int disp_id, u32 clone)
{
	u32 max_clone, cap;

	if (!g_mi || !disp_ok(disp_id))
		return;
	max_clone = k618_max_clone(disp_id);
	if (max_clone)
		clone = min(clone, max_clone);
	if (disp_id == MI_DISP_PRIMARY && g_mi->thermal_bl_state > 0 && max_clone) {
		cap = (g_mi->thermal_bl_state < max_clone) ?
			(max_clone - g_mi->thermal_bl_state) : 0;
		if (clone > cap)
			clone = cap;
	}
	g_mi->brightness_clone[disp_id] = clone;
	k618_notify_u32(disp_id, MI_DISP_EVENT_BRIGHTNESS_CLONE, clone);
	k618_clone_fallback(disp_id, clone);
}

static void k618_set_clone(int disp_id, u32 clone)
{
	u32 max_clone;

	if (!g_mi || !disp_ok(disp_id))
		return;
	max_clone = k618_max_clone(disp_id);
	if (max_clone)
		clone = min(clone, max_clone);
	g_mi->real_brightness_clone[disp_id] = clone;
	g_mi->clone_written[disp_id] = true;
	k618_apply_clone(disp_id, clone);
}

/* ---- Thermal cooling device "brightness0-clone" for mi_thermald ---- */

static int k618_bl_cdev_get_max_state(struct thermal_cooling_device *cdev,
				      unsigned long *state)
{
	*state = k618_max_clone(MI_DISP_PRIMARY);
	return 0;
}

static int k618_bl_cdev_get_cur_state(struct thermal_cooling_device *cdev,
				      unsigned long *state)
{
	struct k618_mi *mi = cdev->devdata;

	*state = mi ? mi->thermal_bl_state : 0;
	return 0;
}

static int k618_bl_cdev_set_cur_state(struct thermal_cooling_device *cdev,
				      unsigned long state)
{
	struct k618_mi *mi = cdev->devdata;
	u32 max_clone;

	if (!mi)
		return -ENODEV;

	max_clone = k618_max_clone(MI_DISP_PRIMARY);
	if (state > max_clone)
		return -EINVAL;

	if (state == mi->thermal_bl_state)
		return 0;

	mi->thermal_bl_state = (u32)state;
	sysfs_notify(&cdev->device.kobj, NULL, "cur_state");

	/* state == 1 (cap == max_clone - 1 == 2046) disables HBM for mi_thermald */
	if (state > 0 && mi->feature_val[MI_DISP_PRIMARY][DISP_FEATURE_HBM])
		k618_set_feature(MI_DISP_PRIMARY, DISP_FEATURE_HBM, 0);

	if (mi->clone_written[MI_DISP_PRIMARY])
		k618_apply_clone(MI_DISP_PRIMARY,
				 mi->real_brightness_clone[MI_DISP_PRIMARY]);

	return 0;
}

static const struct thermal_cooling_device_ops k618_bl_cdev_ops = {
	.get_max_state = k618_bl_cdev_get_max_state,
	.get_cur_state = k618_bl_cdev_get_cur_state,
	.set_cur_state = k618_bl_cdev_set_cur_state,
};

/* ---- Panel-on dimming workqueue ---- */

static void k618_dimming_fn(struct work_struct *w)
{
	struct delayed_work *dw = to_delayed_work(w);
	struct k618_mi *mi = g_mi;
	int id;

	if (!mi)
		return;
	for (id = 0; id < MI_DISP_MAX; id++)
		if (dw == &mi->dimming_work[id])
			break;
	if (id < MI_DISP_MAX) {
		struct dsi_display *d = mi->disp[id];

		if (k618_disp_suspended(d) || !d->panel ||
		    d->panel->power_mode != SDE_MODE_DPMS_ON)
			return;
		k618_set_feature(id, DISP_FEATURE_DIMMING, 1);
	}
}

/* ---- Hooks called from dsi_panel.c / dsi_display.c / sde_connector.c ---- */

void k618_mi_disp_set_bl_dev(int disp_id, struct backlight_device *bd)
{
	if (!g_mi || !disp_ok(disp_id))
		return;
	g_mi->bl_dev[disp_id] = bd;
	if (bd && !g_mi->clone_written[disp_id]) {
		g_mi->brightness_clone[disp_id] = bd->props.brightness;
		g_mi->real_brightness_clone[disp_id] = bd->props.brightness;
	}
}

void k618_mi_disp_attach(struct dsi_display *d)
{
	struct k618_mi *mi = g_mi;
	int id;

	if (!mi || !d)
		return;
	id = k618_disp_id_of(d);
	mi->disp[id] = d;
	if (d->panel)
		k618_parse_panel(id, d->panel);
}

/* Called from dsi_panel_enable() with panel_lock held */
void k618_mi_disp_panel_on(struct dsi_panel *panel)
{
	struct k618_mi *mi = g_mi;
	struct dsi_display *d;
	int id;
	u32 delay_ms;

	if (!mi || !panel || !panel->host)
		return;
	d = container_of(panel->host, struct dsi_display, host);
	id = k618_disp_id_of(d);
	mi->disp[id] = d;
	k618_parse_panel(id, panel);
	mi->cfg[id].dimming_blocked = false;
	mi->cfg[id].applied_doze = DOZE_TO_NORMAL;
	mi->doze_brightness[id] = DOZE_TO_NORMAL;

	k618_stats_active(id, true);
	k618_notify_u32(id, MI_DISP_EVENT_POWER, SDE_MODE_DPMS_ON);

	if (ic_dimming) {
		delay_ms = mi->cfg[id].dimming_delay_ms;
		mod_delayed_work(system_wq, &mi->dimming_work[id],
				 msecs_to_jiffies(delay_ms));
	}
}

/* Called from dsi_panel_disable() with panel_lock held */
void k618_mi_disp_panel_off(struct dsi_panel *panel)
{
	struct k618_mi *mi = g_mi;
	int id;

	if (!mi || !panel)
		return;
	id = k618_panel_id_of(panel);
	/* Non-blocking cancel because caller holds panel_lock */
	cancel_delayed_work(&mi->dimming_work[id]);
	mi->cfg[id].dimming_blocked = false;
	mi->cfg[id].applied_doze = DOZE_TO_NORMAL;
	mi->doze_brightness[id] = DOZE_TO_NORMAL;
	mi->feature_val[id][DISP_FEATURE_HBM] = 0;

	k618_stats_active(id, false);
	k618_notify_u32(id, MI_DISP_EVENT_POWER, SDE_MODE_DPMS_OFF);
}

/* Called from dsi_display_enable() continuous-splash path (no panel_lock held) */
void k618_mi_disp_splash(struct dsi_panel *panel)
{
	struct dsi_display *d;
	int id;

	if (!g_mi || !panel || !panel->host)
		return;
	d = container_of(panel->host, struct dsi_display, host);
	id = k618_disp_id_of(d);
	g_mi->disp[id] = d;
	k618_parse_panel(id, panel);
	k618_stats_active(id, true);
	if (panel->cur_mode) {
		u32 fps = panel->cur_mode->timing.refresh_rate;

		g_mi->cfg[id].cur_fps = fps;
		k618_stats_fps(id, fps);
	}
	k618_notify_u32(id, MI_DISP_EVENT_POWER, SDE_MODE_DPMS_ON);
	if (ic_dimming)
		mod_delayed_work(system_wq, &g_mi->dimming_work[id],
				 msecs_to_jiffies(g_mi->cfg[id].dimming_delay_ms));
}

/* Called from dsi_panel_set_backlight() (DCS) with panel_lock held */
void k618_mi_disp_bl(struct dsi_panel *panel, u32 bl_lvl)
{
	int id;
	unsigned long flags;

	if (!g_mi || !panel)
		return;
	id = k618_panel_id_of(panel);
	g_mi->cfg[id].last_bl = bl_lvl;
	if (bl_lvl > 0)
		g_mi->cfg[id].last_no_zero_bl = bl_lvl;

	spin_lock_irqsave(&g_mi->stats_lock, flags);
	g_mi->stats[id].bl_level_integral += bl_lvl;
	spin_unlock_irqrestore(&g_mi->stats_lock, flags);

	k618_notify_u32(id, MI_DISP_EVENT_51_BRIGHTNESS, bl_lvl);
	k618_notify_u32(id, MI_DISP_EVENT_BACKLIGHT, bl_lvl);
}

/* Called from dsi_panel_switch() with panel_lock held */
void k618_mi_disp_timing_switch(struct dsi_panel *panel)
{
	int id;
	u32 fps;

	if (!g_mi || !panel || !panel->cur_mode)
		return;
	id = k618_panel_id_of(panel);
	fps = panel->cur_mode->timing.refresh_rate;
	if (fps && fps != g_mi->cfg[id].cur_fps) {
		g_mi->cfg[id].cur_fps = fps;
		k618_stats_fps(id, fps);
		k618_notify_u32(id, MI_DISP_EVENT_FPS, fps);
	}
}

/* Called from dsi_panel_set_lp1/lp2() after LP command, panel_lock held */
void k618_mi_disp_post_lp(struct dsi_panel *panel, int power_mode, int rc)
{
	int id;
	u32 doze;

	if (!g_mi || !panel || rc)
		return;
	id = k618_panel_id_of(panel);
	k618_parse_panel(id, panel);
	cancel_delayed_work(&g_mi->dimming_work[id]);
	g_mi->cfg[id].dimming_blocked = true;
	k618_notify_u32(id, MI_DISP_EVENT_POWER, (u32)power_mode);
	doze = g_mi->doze_brightness[id];
	if (doze_cmd && (doze == DOZE_BRIGHTNESS_HBM || doze == DOZE_BRIGHTNESS_LBM)) {
		if (g_mi->cfg[id].applied_doze != doze) {
			enum dsi_cmd_set_type cmd = (doze == DOZE_BRIGHTNESS_HBM) ?
				DSI_CMD_SET_MI_DOZE_HBM : DSI_CMD_SET_MI_DOZE_LBM;
			if (!dsi_panel_tx_cmd_set(panel, cmd, false))
				g_mi->cfg[id].applied_doze = doze;
		}
	}
}

/* Called from dsi_panel_set_nolp() before DSI_CMD_SET_NOLP, panel_lock held */
void k618_mi_disp_pre_nolp(struct dsi_panel *panel)
{
	int id;
	struct k618_panel_cfg *cfg;
	u32 bl;

	if (!g_mi || !panel)
		return;
	id = k618_panel_id_of(panel);
	k618_parse_panel(id, panel);
	cfg = &g_mi->cfg[id];
	if (cfg->bl_nolp_enable && cfg->bl_nolp_index >= 0) {
		bl = cfg->last_no_zero_bl ? cfg->last_no_zero_bl : cfg->last_bl;
		if (bl)
			k618_patch_cmd_51(panel, DSI_CMD_SET_NOLP,
					  cfg->bl_nolp_index, bl);
	}
}

/* Called from dsi_panel_set_nolp() after DSI_CMD_SET_NOLP, panel_lock held */
void k618_mi_disp_post_nolp(struct dsi_panel *panel, int rc)
{
	int id;

	if (!g_mi || !panel || rc)
		return;
	id = k618_panel_id_of(panel);
	g_mi->cfg[id].dimming_blocked = false;
	g_mi->cfg[id].applied_doze = DOZE_TO_NORMAL;
	if (g_mi->doze_brightness[id] != DOZE_TO_NORMAL) {
		g_mi->doze_brightness[id] = DOZE_TO_NORMAL;
		g_mi->feature_val[id][DISP_FEATURE_DOZE_BRIGHTNESS] = DOZE_TO_NORMAL;
		k618_notify_u32(id, MI_DISP_EVENT_DOZE, DOZE_TO_NORMAL);
	}
	k618_notify_u32(id, MI_DISP_EVENT_POWER, SDE_MODE_DPMS_ON);
	if (ic_dimming)
		mod_delayed_work(system_wq, &g_mi->dimming_work[id],
				 msecs_to_jiffies(g_mi->cfg[id].dimming_delay_ms));
}

/* ---- Char device /dev/mi_display/disp_feature ---- */

static int k618_open(struct inode *ino, struct file *f)
{
	struct k618_client *c;
	unsigned long flags;

	if (!g_mi)
		return -ENODEV;
	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	init_waitqueue_head(&c->event_wait);
	INIT_LIST_HEAD(&c->event_list);
	mutex_init(&c->event_lock);
	c->event_space = 4096;
	spin_lock_irqsave(&g_mi->client_lock, flags);
	list_add_tail(&c->link, &g_mi->client_list);
	spin_unlock_irqrestore(&g_mi->client_lock, flags);
	f->private_data = c;
	return 0;
}

static int k618_release(struct inode *ino, struct file *f)
{
	struct k618_client *c = f->private_data;
	struct k618_pending *e, *t;
	unsigned long flags;
	int id, bit;

	if (!c)
		return 0;
	if (g_mi) {
		spin_lock_irqsave(&g_mi->client_lock, flags);
		list_del(&c->link);
		list_for_each_entry_safe(e, t, &c->event_list, link) {
			list_del(&e->link);
			kfree(e);
		}
		spin_unlock_irqrestore(&g_mi->client_lock, flags);
		for (id = 0; id < MI_DISP_MAX; id++)
			for_each_set_bit(bit, c->evbit[id], MI_DISP_EVENT_MAX)
				if (bit == MI_DISP_EVENT_BRIGHTNESS_CLONE)
					atomic_dec(&g_mi->clone_subs);
	}
	kfree(c);
	return 0;
}

static __poll_t k618_poll(struct file *f, struct poll_table_struct *wait)
{
	struct k618_client *c = f->private_data;

	poll_wait(f, &c->event_wait, wait);
	return list_empty(&c->event_list) ? 0 : (EPOLLIN | EPOLLRDNORM);
}

static ssize_t k618_read(struct file *f, char __user *buf, size_t count, loff_t *off)
{
	struct k618_client *c = f->private_data;
	int ret;

	ret = mutex_lock_interruptible(&c->event_lock);
	if (ret)
		return ret;
	for (;;) {
		struct k618_pending *e = NULL;
		u32 len;

		spin_lock_irq(&g_mi->client_lock);
		if (!list_empty(&c->event_list)) {
			e = list_first_entry(&c->event_list, struct k618_pending, link);
			list_del(&e->link);
		}
		spin_unlock_irq(&g_mi->client_lock);

		if (!e) {
			if (ret)
				break;
			if (f->f_flags & O_NONBLOCK) {
				ret = -EAGAIN;
				break;
			}
			mutex_unlock(&c->event_lock);
			ret = wait_event_interruptible(c->event_wait,
						       !list_empty(&c->event_list));
			if (ret >= 0)
				ret = mutex_lock_interruptible(&c->event_lock);
			if (ret)
				return ret;
			continue;
		}
		len = e->event.base.length;
		if (len > count - ret) {
			spin_lock_irq(&g_mi->client_lock);
			list_add(&e->link, &c->event_list);
			spin_unlock_irq(&g_mi->client_lock);
			if (ret == 0)
				ret = -EINVAL;
			else
				wake_up_interruptible(&c->event_wait);
			break;
		}
		if (copy_to_user(buf + ret, &e->event, len)) {
			if (ret == 0)
				ret = -EFAULT;
			spin_lock_irq(&g_mi->client_lock);
			list_add(&e->link, &c->event_list);
			spin_unlock_irq(&g_mi->client_lock);
			wake_up_interruptible(&c->event_wait);
			break;
		}
		spin_lock_irq(&g_mi->client_lock);
		c->event_space += len;
		spin_unlock_irq(&g_mi->client_lock);
		ret += len;
		kfree(e);
	}
	mutex_unlock(&c->event_lock);
	return ret;
}

static int k618_do_register(struct k618_client *c, void *data, bool on)
{
	struct disp_event_req *r = data;

	if (!disp_ok(r->base.disp_id) || r->type >= MI_DISP_EVENT_MAX)
		return -EINVAL;
	mutex_lock(&c->event_lock);
	if (on && !test_and_set_bit(r->type, c->evbit[r->base.disp_id])) {
		if (r->type == MI_DISP_EVENT_BRIGHTNESS_CLONE)
			atomic_inc(&g_mi->clone_subs);
	} else if (!on && test_and_clear_bit(r->type, c->evbit[r->base.disp_id])) {
		if (r->type == MI_DISP_EVENT_BRIGHTNESS_CLONE)
			atomic_dec(&g_mi->clone_subs);
	}
	mutex_unlock(&c->event_lock);
	return 0;
}

static long k618_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct k618_client *c = f->private_data;
	unsigned int nr = _IOC_NR(cmd), sz = _IOC_SIZE(cmd);
	u8 kdata[64] = { 0 };
	int disp_id, rc = 0;

	if (!g_mi || nr >= MI_DISP_IOCTL_NR_MAX || sz > sizeof(kdata))
		return -EINVAL;
	if ((cmd & IOC_IN) && sz && copy_from_user(kdata, (void __user *)arg, sz))
		return -EFAULT;
	disp_id = ((struct disp_base *)kdata)->disp_id;

	switch (nr) {
	case _IOC_NR(MI_DISP_IOCTL_VERSION):
		((struct disp_version *)kdata)->version = MI_DISP_FEATURE_VERSION;
		break;
	case _IOC_NR(MI_DISP_IOCTL_REGISTER_EVENT):
		rc = k618_do_register(c, kdata, true);
		break;
	case _IOC_NR(MI_DISP_IOCTL_DEREGISTER_EVENT):
		rc = k618_do_register(c, kdata, false);
		break;
	case _IOC_NR(MI_DISP_IOCTL_SET_FEATURE): {
		struct disp_feature_req *r = (void *)kdata;

		rc = k618_set_feature(r->base.disp_id, r->feature_id, r->feature_val);
		break;
	}
	case _IOC_NR(MI_DISP_IOCTL_GET_FEATURE): {
		struct disp_feature_req *r = (void *)kdata;

		if (disp_ok(disp_id) && r->feature_id < DISP_FEATURE_MAX)
			r->feature_val = g_mi->feature_val[disp_id][r->feature_id];
		else
			rc = -EINVAL;
		break;
	}
	case _IOC_NR(MI_DISP_IOCTL_SET_DOZE_BRIGHTNESS): {
		struct disp_doze_brightness_req *r = (void *)kdata;

		rc = k618_set_doze(r->base.disp_id, r->doze_brightness);
		break;
	}
	case _IOC_NR(MI_DISP_IOCTL_GET_DOZE_BRIGHTNESS): {
		struct disp_doze_brightness_req *r = (void *)kdata;

		r->doze_brightness = disp_ok(disp_id) ? g_mi->doze_brightness[disp_id] : 0;
		break;
	}
	case _IOC_NR(MI_DISP_IOCTL_GET_BRIGHTNESS): {
		struct disp_brightness_req *r = (void *)kdata;

		if (disp_ok(disp_id)) {
			u32 bl = g_mi->cfg[disp_id].last_bl;

			if (!bl && g_mi->bl_dev[disp_id])
				bl = g_mi->bl_dev[disp_id]->props.brightness;
			r->brightness = bl;
			r->brightness_clone = g_mi->clone_written[disp_id] ?
				g_mi->brightness_clone[disp_id] : bl;
		}
		break;
	}
	case _IOC_NR(MI_DISP_IOCTL_GET_FPS): {
		struct disp_fps_info *r = (void *)kdata;

		r->fps = k618_get_live_fps(disp_id);
		break;
	}
	case _IOC_NR(MI_DISP_IOCTL_GET_PANEL_INFO): {
		struct disp_panel_info *r = (void *)kdata;
		char line[160], name[128];
		int n = scnprintf(line, sizeof(line), "panel_name=%s\n",
				  k618_panel_name(disp_id, name, sizeof(name)));

		if (r->info && r->info_len &&
		    copy_to_user(r->info, line, min_t(u32, r->info_len, n + 1)))
			rc = -EFAULT;
		r->info_len = n;
		break;
	}
	case _IOC_NR(MI_DISP_IOCTL_GET_WP_INFO): {
		struct disp_wp_info *r = (void *)kdata;
		char line[80];
		int n = k618_wp(disp_id, line, sizeof(line));

		if (r->info && r->info_len &&
		    copy_to_user(r->info, line, min_t(u32, r->info_len, n + 1)))
			rc = -EFAULT;
		r->info_len = n;
		break;
	}
	default:
		/* WRITE/READ_DSI_CMD, SET_LOCAL_HBM, extras: accept cleanly */
		break;
	}

	if ((cmd & IOC_OUT) && sz && copy_to_user((void __user *)arg, kdata, sz))
		return -EFAULT;
	return rc;
}

#ifdef CONFIG_COMPAT
struct compat_disp_info_req {
	struct disp_base base;
	__u32 info_len;
	compat_uptr_t info;
};

static long k618_compat_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd);

	if (nr == _IOC_NR(MI_DISP_IOCTL_GET_PANEL_INFO) ||
	    nr == _IOC_NR(MI_DISP_IOCTL_GET_WP_INFO)) {
		struct compat_disp_info_req c_req;
		char line[160], name[128];
		int n;

		if (!g_mi)
			return -EINVAL;
		if (copy_from_user(&c_req, compat_ptr(arg), sizeof(c_req)))
			return -EFAULT;
		if (nr == _IOC_NR(MI_DISP_IOCTL_GET_PANEL_INFO))
			n = scnprintf(line, sizeof(line), "panel_name=%s\n",
				      k618_panel_name(c_req.base.disp_id, name, sizeof(name)));
		else
			n = k618_wp(c_req.base.disp_id, line, sizeof(line));

		if (c_req.info && c_req.info_len &&
		    copy_to_user(compat_ptr(c_req.info), line,
				 min_t(u32, c_req.info_len, n + 1)))
			return -EFAULT;
		c_req.info_len = n;
		if (copy_to_user(compat_ptr(arg), &c_req, sizeof(c_req)))
			return -EFAULT;
		return 0;
	}
	return k618_ioctl(f, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static const struct file_operations k618_fops = {
	.owner          = THIS_MODULE,
	.open           = k618_open,
	.release        = k618_release,
	.unlocked_ioctl = k618_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl   = k618_compat_ioctl,
#endif
	.poll           = k618_poll,
	.read           = k618_read,
	.llseek         = noop_llseek,
};

/* ---- Sysfs /sys/class/mi_display/disp-DSI-0/ ---- */

static int k618_dev_id(struct device *d)
{
	return (g_mi && d == g_mi->ddev[MI_DISP_SECONDARY]) ?
		MI_DISP_SECONDARY : MI_DISP_PRIMARY;
}

static ssize_t panel_info_show(struct device *d, struct device_attribute *a, char *b)
{
	char name[128];

	return sysfs_emit(b, "panel_name=%s\n",
			  k618_panel_name(k618_dev_id(d), name, sizeof(name)));
}
static DEVICE_ATTR_RO(panel_info);

static ssize_t wp_info_show(struct device *d, struct device_attribute *a, char *b)
{
	return k618_wp(k618_dev_id(d), b, PAGE_SIZE);
}
static DEVICE_ATTR_RO(wp_info);

static ssize_t panel_build_id_show(struct device *d, struct device_attribute *a, char *b)
{
	return sysfs_emit(b, "Unsupported\n");
}
static DEVICE_ATTR_RO(panel_build_id);

static ssize_t dynamic_fps_show(struct device *d, struct device_attribute *a, char *b)
{
	return sysfs_emit(b, "%u\n", k618_get_live_fps(k618_dev_id(d)));
}
static DEVICE_ATTR_RO(dynamic_fps);

static ssize_t hw_vsync_info_show(struct device *d, struct device_attribute *a, char *b)
{
	int id = k618_dev_id(d);
	u32 fps = k618_get_live_fps(id);
	const char *mode_str = "dsi_cmd";
	struct dsi_display *disp = g_mi ? g_mi->disp[id] : NULL;

	if (disp && disp->panel && disp->panel->panel_mode == DSI_OP_VIDEO_MODE)
		mode_str = "dsi_video";
	return sysfs_emit(b, "fps: %u.000 vsync_period_ns:%u panel_mode:%s panel_type:%s\n",
			  fps, fps ? 1000000000U / fps : 0, mode_str,
			  id == MI_DISP_SECONDARY ? "secondary" : "primary");
}
static DEVICE_ATTR_RO(hw_vsync_info);

static ssize_t max_brightness_clone_show(struct device *d, struct device_attribute *a, char *b)
{
	return sysfs_emit(b, "%u\n", k618_max_clone(k618_dev_id(d)));
}
static ssize_t max_brightness_clone_store(struct device *d, struct device_attribute *a,
					  const char *b, size_t n)
{
	return n;
}
static DEVICE_ATTR(max_brightness_clone, 0664,
		   max_brightness_clone_show, max_brightness_clone_store);

static ssize_t brightness_clone_show(struct device *d, struct device_attribute *a, char *b)
{
	int id = k618_dev_id(d);
	u32 val;

	if (!g_mi)
		return -ENODEV;
	if (g_mi->clone_written[id])
		val = g_mi->brightness_clone[id];
	else if (g_mi->bl_dev[id])
		val = g_mi->bl_dev[id]->props.brightness;
	else
		val = g_mi->cfg[id].last_bl;
	return sysfs_emit(b, "%u\n", val);
}
static ssize_t brightness_clone_store(struct device *d, struct device_attribute *a,
				      const char *b, size_t n)
{
	u32 v;

	if (kstrtou32(b, 0, &v))
		return -EINVAL;
	k618_set_clone(k618_dev_id(d), v);
	return n;
}
static DEVICE_ATTR(brightness_clone, 0664, brightness_clone_show, brightness_clone_store);

static ssize_t doze_brightness_show(struct device *d, struct device_attribute *a, char *b)
{
	return sysfs_emit(b, "%u\n", g_mi->doze_brightness[k618_dev_id(d)]);
}
static ssize_t doze_brightness_store(struct device *d, struct device_attribute *a,
				     const char *b, size_t n)
{
	u32 v;

	if (kstrtou32(b, 0, &v))
		return -EINVAL;
	k618_set_doze(k618_dev_id(d), v);
	return n;
}
static DEVICE_ATTR(doze_brightness, 0664, doze_brightness_show, doze_brightness_store);

static ssize_t disp_param_show(struct device *d, struct device_attribute *a, char *b)
{
	int id = k618_dev_id(d), i, n = 0;

	n += sysfs_emit_at(b, n, "%40s: feature value\n", "feature name[feature id]");
	for (i = 0; i <= DISP_FEATURE_BACKLIGHT; i++)
		n += sysfs_emit_at(b, n, "%36s[%02d]: %d\n",
				   k618_feature_name(i), i, g_mi->feature_val[id][i]);
	return n;
}
static ssize_t disp_param_store(struct device *d, struct device_attribute *a,
				const char *b, size_t n)
{
	int id = k618_dev_id(d), fid, val;

	if (sscanf(b, "%d %d", &fid, &val) != 2)
		return -EINVAL;
	k618_set_feature(id, (u32)fid, val);
	return n;
}
static DEVICE_ATTR(disp_param, 0664, disp_param_show, disp_param_store);

static ssize_t disp_count_show(struct device *d, struct device_attribute *a, char *b)
{
	int id = k618_dev_id(d);
	struct k618_disp_stats st;
	unsigned long flags;
	u64 active_jiffies;
	u64 active_secs;

	spin_lock_irqsave(&g_mi->stats_lock, flags);
	st = g_mi->stats[id];
	active_jiffies = st.active_jiffies;
	if (st.active)
		active_jiffies += get_jiffies_64() - st.active_since_jiffies;
	spin_unlock_irqrestore(&g_mi->stats_lock, flags);

	active_secs = div_u64(active_jiffies, HZ);
	return sysfs_emit(b,
			  "panel_active=%llu\npanel_kickoff_count=0\nkernel_boottime=0\n"
			  "kernel_rtctime=0\nkernel_days=0\nbl_duration=%llu\n"
			  "bl_level_integral=%llu\nbl_highlevel_duration=0\n"
			  "bl_lowlevel_duration=0\nhbm_duration=0\nhbm_times=%u\n"
			  "fps1_times=0\nfps10_times=0\nfps24_times=0\nfps30_times=0\n"
			  "fps40_times=0\nfps48_times=0\nfps50_times=0\nfps60_times=%u\n"
			  "fps90_times=%u\nfps120_times=%u\nfps144_times=0\n"
			  "panel_id=0x%llx\npoweron_cost_avg=0\nesd_times=0\n"
			  "te_lost_times=0\nunderrun_times=0\noverflow_times=0\n"
			  "pingpong_timeout_times=0\ncommit_long_times=0\n"
			  "cmdq_timeout_times=0\ntpidle_times=0\nrecord_end=0\n",
			  active_secs, active_secs, st.bl_level_integral,
			  st.hbm_times, st.fps60_times, st.fps90_times,
			  st.fps120_times, g_mi->cfg[id].panel_id);
}
static ssize_t disp_count_store(struct device *d, struct device_attribute *a,
				const char *b, size_t n)
{
	return n;
}
static DEVICE_ATTR(disp_count, 0664, disp_count_show, disp_count_store);

static ssize_t cell_id_show(struct device *d, struct device_attribute *a, char *b)
{
	return sysfs_emit(b, "\n");
}
static DEVICE_ATTR_RO(cell_id);

static ssize_t flatmode_check_show(struct device *d, struct device_attribute *a, char *b)
{
	return sysfs_emit(b, "1\n");
}
static DEVICE_ATTR_RO(flatmode_check);

static ssize_t k618_zero_show(struct device *d, struct device_attribute *a, char *b)
{
	return sysfs_emit(b, "0\n");
}
static ssize_t k618_drop_store(struct device *d, struct device_attribute *a,
			       const char *b, size_t n)
{
	return n;
}
static DEVICE_ATTR(mipi_rw, 0664, k618_zero_show, k618_drop_store);
static DEVICE_ATTR(pps_rw, 0644, k618_zero_show, k618_drop_store);
static DEVICE_ATTR(dsi_phy_rw, 0644, k618_zero_show, k618_drop_store);
static DEVICE_ATTR(dsi_porch_rw, 0644, k618_zero_show, k618_drop_store);

static struct attribute *k618_attrs[] = {
	&dev_attr_panel_info.attr,
	&dev_attr_wp_info.attr,
	&dev_attr_panel_build_id.attr,
	&dev_attr_dynamic_fps.attr,
	&dev_attr_hw_vsync_info.attr,
	&dev_attr_max_brightness_clone.attr,
	&dev_attr_brightness_clone.attr,
	&dev_attr_doze_brightness.attr,
	&dev_attr_disp_param.attr,
	&dev_attr_disp_count.attr,
	&dev_attr_cell_id.attr,
	&dev_attr_flatmode_check.attr,
	&dev_attr_mipi_rw.attr,
	&dev_attr_pps_rw.attr,
	&dev_attr_dsi_phy_rw.attr,
	&dev_attr_dsi_porch_rw.attr,
	NULL,
};
ATTRIBUTE_GROUPS(k618);

static void k618_ownership(const struct device *d, kuid_t *uid, kgid_t *gid)
{
	*uid = make_kuid(&init_user_ns, owner_uid);
	*gid = make_kgid(&init_user_ns, owner_gid);
}

static char *k618_devnode(const struct device *d, umode_t *mode)
{
	return kasprintf(GFP_KERNEL, "mi_display/%s", dev_name(d));
}

/* ---- Init / Exit ---- */

int k618_mi_disp_init(void)
{
	struct k618_mi *mi;
	int rc, id;

	if (g_mi)
		return 0;

	mi = kzalloc(sizeof(*mi), GFP_KERNEL);
	if (!mi)
		return -ENOMEM;

	INIT_LIST_HEAD(&mi->client_list);
	spin_lock_init(&mi->client_lock);
	spin_lock_init(&mi->stats_lock);
	spin_lock_init(&mi->ws_lock);
	atomic_set(&mi->clone_subs, 0);
	for (id = 0; id < MI_DISP_MAX; id++)
		INIT_DELAYED_WORK(&mi->dimming_work[id], k618_dimming_fn);

	rc = alloc_chrdev_region(&mi->dev_id, 0, 1, "disp_feature");
	if (rc)
		goto err_free;
	cdev_init(&mi->cdev, &k618_fops);
	mi->cdev.owner = THIS_MODULE;
	rc = cdev_add(&mi->cdev, mi->dev_id, 1);
	if (rc)
		goto err_region;

	mi->class = class_create("mi_display");
	if (IS_ERR(mi->class)) {
		rc = PTR_ERR(mi->class);
		goto err_cdev;
	}
	mi->class->devnode = k618_devnode;
	mi->class->get_ownership = k618_ownership;

	mi->pdev = device_create(mi->class, NULL, mi->dev_id, NULL, "disp_feature");
	if (IS_ERR(mi->pdev)) {
		rc = PTR_ERR(mi->pdev);
		goto err_class;
	}
	g_mi = mi;

	mi->ddev[MI_DISP_PRIMARY] =
		device_create_with_groups(mi->class, mi->pdev, MKDEV(0, 0), NULL,
					  k618_groups, "disp-DSI-%d", MI_DISP_PRIMARY);
	if (IS_ERR(mi->ddev[MI_DISP_PRIMARY])) {
		pr_err("disp-DSI-0 device failed (%ld)\n",
		       PTR_ERR(mi->ddev[MI_DISP_PRIMARY]));
		mi->ddev[MI_DISP_PRIMARY] = NULL;
	}

	mi->ws = wakeup_source_register(NULL, "mi_disp");

	mi->bl_cdev = thermal_cooling_device_register("brightness0-clone", mi,
						      &k618_bl_cdev_ops);
	if (IS_ERR(mi->bl_cdev)) {
		pr_err("brightness0-clone cdev failed (%ld)\n",
		       PTR_ERR(mi->bl_cdev));
		mi->bl_cdev = NULL;
	}

	pr_info("ready: /dev/mi_display/disp_feature (v%#06x), /sys/class/mi_display/disp-DSI-0\n",
		MI_DISP_FEATURE_VERSION);
	return 0;

err_class:
	class_destroy(mi->class);
err_cdev:
	cdev_del(&mi->cdev);
err_region:
	unregister_chrdev_region(mi->dev_id, 1);
err_free:
	kfree(mi);
	return rc;
}

void k618_mi_disp_exit(void)
{
	struct k618_mi *mi = g_mi;
	int id;

	if (!mi)
		return;
	g_mi = NULL;
	if (mi->bl_cdev)
		thermal_cooling_device_unregister(mi->bl_cdev);
	for (id = 0; id < MI_DISP_MAX; id++) {
		cancel_delayed_work_sync(&mi->dimming_work[id]);
		if (mi->ddev[id])
			device_unregister(mi->ddev[id]);
	}
	wakeup_source_unregister(mi->ws);
	device_destroy(mi->class, mi->dev_id);
	class_destroy(mi->class);
	cdev_del(&mi->cdev);
	unregister_chrdev_region(mi->dev_id, 1);
	kfree(mi);
}
