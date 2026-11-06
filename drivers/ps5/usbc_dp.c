// SPDX-License-Identifier: GPL-2.0-only

#define pr_fmt(fmt) "ps5-usbc: " fmt

#include <linux/module.h>
#include <linux/delay.h>
#include <linux/notifier.h>
#include <linux/ps5.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/blkdev.h>
#include <linux/fs_struct.h>
#include <linux/mount.h>
#include <linux/pid.h>
#include <linux/pid_namespace.h>
#include <linux/sched/task.h>

#include <linux/unaligned.h>
#include <linux/sysfs.h>
#include <linux/usb.h>
#include <linux/workqueue.h>
#include <drm/display/drm_dp.h>

#define PS5_USBC_PORT 0
#define USBC_GET_DEV_CONN_STATE 0x0c
#define USBC_SET_PDCON_OP_MODE 0x10
#define USBC_GET_PDCON_OP_MODE 0x11
#define USBC_NOTIFY_SOC_WORKING 0x15
#define USBC_SET_SUPPORTED_DEVICES 0x19
#define USBC_MODE_NORMAL 5

static int enable = -1;
module_param(enable, int, 0444);
MODULE_PARM_DESC(enable, "USB-C DisplayPort: -1 auto, when a display appears (default); 0 off; 1 at boot (resets any USB device on the port)");

static unsigned int dp_lanes = 4;
module_param(dp_lanes, uint, 0444);
MODULE_PARM_DESC(dp_lanes, "Maximum source lane budget: 4 (default), or 2; actual link is negotiated independently of controller mode");

static unsigned int pdcon_mode = USBC_MODE_NORMAL;
module_param(pdcon_mode, uint, 0444);
MODULE_PARM_DESC(pdcon_mode, "USB-C controller operating mode: 5=NORMAL, 3=DETECT_ONLY, 4=USB_CHARGING (default: 5)");

static bool probe_without_hpd;
module_param(probe_without_hpd, bool, 0444);
MODULE_PARM_DESC(probe_without_hpd, "Probe native AUX with low HPD; connect only after a valid DPCD reply (default: off)");

static char *extra_device;
module_param(extra_device, charp, 0444);
MODULE_PARM_DESC(extra_device, "Extra DP partners for the supported-device table, from their USB-PD identity: up to 5 comma-separated VID:PID or VID:PIDMIN-PIDMAX in hex (default: none)");

static unsigned int extra_flags;
module_param(extra_flags, uint, 0444);
MODULE_PARM_DESC(extra_flags, "Table flags for extra_device: bit 0 PDOnly, bit 1 Caesar (default: 0)");

static bool learn;
module_param(learn, bool, 0644);
MODULE_PARM_DESC(learn, "Add the vendor of a USB Billboard device that reports DisplayPort not configured to the table (default: off)");

static char *probe_vendors = "2109,0bda,04b4,0451,048d,0424,1fc9,1f29";
module_param(probe_vendors, charp, 0444);
MODULE_PARM_DESC(probe_vendors, "USB-C PD chip vendors tried after the display's own USB vendors, comma-separated hex (default: VIA, Realtek, Cypress, TI, ITE, Microchip, NXP, Analogix)");

static DEFINE_MUTEX(usbc_lock);
static u16 learned_vid[5];
static int learned_count;

static u16 trial_vid[5];
static int trial_count;

static int learned_get(char *buf, const struct kernel_param *kp)
{
	int i, n = 0;

	mutex_lock(&usbc_lock);
	for (i = 0; i < learned_count; i++)
		n += sysfs_emit_at(buf, n, "%s%04x:0000-ffff", i ? "," : "", learned_vid[i]);
	mutex_unlock(&usbc_lock);
	return n + sysfs_emit_at(buf, n, "\n");
}

static const struct kernel_param_ops learned_ops = {
	.get = learned_get,
};
module_param_cb(learned, &learned_ops, NULL, 0444);
MODULE_PARM_DESC(learned, "Display vendors found this boot, in extra_device format (read only)");

static u8 saved_mode;
static bool saved_mode_valid;

static int aux = 1;
module_param(aux, int, 0444);
MODULE_PARM_DESC(aux, "Zero-based USB-C AUX index (default: 1 on FAT; -1: use VBIOS USB-C flag)");
static int hpd = 1;
module_param(hpd, int, 0444);
MODULE_PARM_DESC(hpd, "Zero-based USB-C HPD index (default: 1 on FAT; -1: use VBIOS USB-C flag)");

bool ps5_usbc_dp_matches_link(unsigned int aux_index, unsigned int hpd_index,
			      bool bios_usbc)
{
	if (aux == -1 && hpd == -1)
		return bios_usbc;
	if (aux < 0 || aux > 5 || hpd < 0 || hpd > 5)
		return false;
	return aux_index == (unsigned int)aux && hpd_index == (unsigned int)hpd;
}
EXPORT_SYMBOL_GPL(ps5_usbc_dp_matches_link);

static BLOCKING_NOTIFIER_HEAD(ps5_usbc_notifiers);

static int check_reply(const struct icc_msg *msg, const struct icc_msg *request,
		       size_t reply_size)
{
	if (msg->magic != 0x42 || msg->unk_04 != 3 || msg->id != request->id ||
	    msg->service_id != request->service_id ||
	    msg->msg_type != (request->msg_type | 0x4000) ||
	    msg->length < sizeof(*msg) + 2 + reply_size ||
	    msg->length > ICC_MSG_MAX_SIZE)
		return -EPROTO;
	if (get_unaligned_le16(msg->data)) {
		pr_warn_ratelimited("service %#x command %#x failed: controller status %#x\n",
				    request->service_id, request->msg_type,
				    get_unaligned_le16(msg->data));
		return -EREMOTEIO;
	}
	return 0;
}

static int checked_query_data(u8 service, u16 command, const u8 *data,
			      size_t data_size, size_t reply_size, u8 *payload)
{
	/* Eight records plus the ICC header. */
	u8 query[94] = {};
	struct icc_msg *request = (struct icc_msg *)query;
	u8 *buffer;
	struct icc_msg *msg;
	int ret;

	if (data_size > sizeof(query) - sizeof(*request))
		return -EMSGSIZE;
	buffer = kzalloc(ICC_MSG_MAX_SIZE, GFP_KERNEL);
	if (!buffer)
		return -ENOMEM;
	msg = (struct icc_msg *)buffer;
	request->service_id = service;
	request->msg_type = command;
	request->length = max_t(size_t, ICC_MSG_MIN_SIZE,
				    sizeof(*request) + data_size);
	memcpy(request->data, data, data_size);

	/* Preserve the request transaction ID. */
	ret = icc_query(query, buffer);
	if (!ret)
		ret = check_reply(msg, request, reply_size);
	if (!ret && reply_size)
		memcpy(payload, msg->data + 2, reply_size);
	kfree(buffer);
	return ret;
}

static int checked_query(u8 service, u16 command, u8 first, u8 second,
			 size_t reply_size, u8 *payload)
{
	u8 data[] = { first, second };

	return checked_query_data(service, command, data, sizeof(data),
				  reply_size, payload);
}

#define USBC_DEVICE_RECORD_SIZE 10

#define USBC_MAX_EXTRA_DEVICES 5

static int usbc_parse_extra_devices(u8 *records)
{
	const char *p = extra_device;
	int count = 0;

	if (!p || !*p)
		return 0;
	if (extra_flags > 3)
		goto invalid;
	while (*p) {
		u16 vid, pid_min, pid_max;
		int fields, end = 0;
		u8 *record = records + count * USBC_DEVICE_RECORD_SIZE;

		if (count == USBC_MAX_EXTRA_DEVICES)
			goto invalid;

		fields = sscanf(p, "%hx:%hx%n-%hx%n", &vid, &pid_min, &end, &pid_max, &end);
		if (fields == 2)
			pid_max = pid_min;
		if ((fields != 2 && fields != 3) || pid_min > pid_max ||
		    (p[end] && p[end] != ','))
			goto invalid;
		put_unaligned_le16(vid, record);
		put_unaligned_le16(pid_min, record + 2);
		put_unaligned_le16(pid_max, record + 4);
		put_unaligned_le32(extra_flags, record + 6);
		count++;
		p += end;
		if (*p == ',' && !*++p)
			goto invalid;
	}
	return count;
invalid:
	pr_warn("ignoring invalid extra_device \"%s\" (flags %u)\n",
		extra_device, extra_flags);
	return 0;
}

static int usbc_send_supported_devices(const u8 *table)
{
	return checked_query_data(ICC_SERVICE_ID_USBC, USBC_SET_SUPPORTED_DEVICES, table,
				  2 + table[1] * USBC_DEVICE_RECORD_SIZE, 0, NULL);
}

static int usbc_set_supported_devices(void)
{
	static const u8 devices[] = {
		PS5_USBC_PORT, 3,
		0x4c, 0x05, 0xde, 0x0c, 0xde, 0x0c, 0x02, 0, 0, 0,
		0x4c, 0x05, 0x6b, 0x0d, 0x75, 0x0d, 0, 0, 0, 0,
		0xe3, 0x05, 0, 0, 0xff, 0xff, 0, 0, 0, 0,
	};
	u8 table[sizeof(devices) + USBC_MAX_EXTRA_DEVICES * USBC_DEVICE_RECORD_SIZE];
	int extra, ret, i;

	BUILD_BUG_ON(sizeof(struct icc_msg) != 12);
	BUILD_BUG_ON(sizeof(devices) != 32);
	extra = usbc_parse_extra_devices(table + sizeof(devices));
	for (i = 0; i < learned_count + trial_count && extra < USBC_MAX_EXTRA_DEVICES;
	     i++, extra++) {
		u8 *record = table + sizeof(devices) + extra * USBC_DEVICE_RECORD_SIZE;

		put_unaligned_le16(i < learned_count ? learned_vid[i] :
				   trial_vid[i - learned_count],
				   record);
		put_unaligned_le16(0, record + 2);
		put_unaligned_le16(0xffff, record + 4);
		put_unaligned_le32(0, record + 6);
	}
	if (!extra) {
		ret = usbc_send_supported_devices(devices);
		if (!ret)
			pr_debug("supported-device table applied\n");
		return ret;
	}

	memcpy(table, devices, sizeof(devices));
	table[1] = 3 + extra;
	ret = usbc_send_supported_devices(table);
	if (!ret) {
		pr_debug("supported-device table applied with extra_device %s, %d learned\n",
			 extra_device ? extra_device : "", learned_count);
		return 0;
	}
	pr_warn("extra_device table rejected (%d); using the original table\n", ret);
	ret = usbc_send_supported_devices(devices);
	if (!ret)
		pr_debug("supported-device table applied\n");
	return ret;
}

static int usbc_query(u16 command, u8 argument, size_t reply_size, u8 *buffer)
{
	return checked_query(ICC_SERVICE_ID_USBC, command, PS5_USBC_PORT,
			     argument, reply_size, buffer);
}

bool ps5_usbc_dp_enabled(void)
{
	return enable != 0;
}
EXPORT_SYMBOL_GPL(ps5_usbc_dp_enabled);

bool ps5_usbc_dp_probe_without_hpd(void)
{
	return probe_without_hpd;
}
EXPORT_SYMBOL_GPL(ps5_usbc_dp_probe_without_hpd);

bool ps5_usbc_dp_receiver_present(const u8 *dpcd, size_t length)
{
	u8 lanes;

	if (length != DP_RECEIVER_CAP_SIZE)
		return false;

	if (!((dpcd[DP_DPCD_REV] >= 0x10 && dpcd[DP_DPCD_REV] <= 0x14) ||
	      (dpcd[DP_DPCD_REV] >= 0x20 && dpcd[DP_DPCD_REV] <= 0x21)))
		return false;
	switch (dpcd[DP_MAX_LINK_RATE]) {
	case DP_LINK_BW_1_62:
	case DP_LINK_BW_2_7:
	case DP_LINK_BW_5_4:
	case DP_LINK_BW_8_1:
		break;
	default:
		return false;
	}
	lanes = dpcd[DP_MAX_LANE_COUNT] & DP_MAX_LANE_COUNT_MASK;
	return lanes == 1 || lanes == 2 || lanes == 4;
}
EXPORT_SYMBOL_GPL(ps5_usbc_dp_receiver_present);

int ps5_usbc_dp_get_mode(u8 *mode)
{
	return usbc_query(USBC_GET_PDCON_OP_MODE, 0, 1, mode);
}
EXPORT_SYMBOL_GPL(ps5_usbc_dp_get_mode);

static int usbc_enable_locked(void)
{
	u8 expected = pdcon_mode;
	u8 observed;
	unsigned int attempt;
	int ret;

	if (!enable)
		return 0;
	if (!spcie_is_initialized())
		return -EPROBE_DEFER;
	if ((dp_lanes != 2 && dp_lanes != 4) || pdcon_mode > 255)
		return -EINVAL;

	if (!saved_mode_valid) {
		ret = ps5_usbc_dp_get_mode(&saved_mode);
		if (ret)
			return ret;
		saved_mode_valid = true;
	}

	ret = usbc_set_supported_devices();
	if (ret)
		return ret;

	ret = checked_query(ICC_SERVICE_ID_DEVICE, 0, 2, 1, 0, NULL);
	if (ret)
		return ret;
	ret = usbc_query(USBC_NOTIFY_SOC_WORKING, 0, 0, NULL);
	if (ret)
		return ret;
	/* Firmware settling delay. */
	msleep(200);

	ret = usbc_query(USBC_SET_PDCON_OP_MODE, expected, 0, NULL);
	if (ret)
		return ret;

	for (attempt = 0; attempt < 40; attempt++) {
		ret = ps5_usbc_dp_get_mode(&observed);
		if (ret)
			return ret;
		if (observed == expected) {
			pr_debug("controller mode %u\n", observed);
			return 0;
		}
		msleep(50);
	}
	return -ETIMEDOUT;
}

int ps5_usbc_dp_enable(void)
{
	int ret = 0;

	mutex_lock(&usbc_lock);

	if (enable > 0 || learned_count)
		ret = usbc_enable_locked();
	mutex_unlock(&usbc_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(ps5_usbc_dp_enable);

void ps5_usbc_dp_disable(void)
{
	int ret;

	if (!enable || !spcie_is_initialized())
		return;
	mutex_lock(&usbc_lock);
	if (saved_mode_valid) {
		ret = usbc_query(USBC_SET_PDCON_OP_MODE, saved_mode, 0, NULL);
		if (ret)
			pr_warn("failed to restore controller mode %u: %d\n", saved_mode, ret);
		else
			saved_mode_valid = false;
	}
	mutex_unlock(&usbc_lock);
}
EXPORT_SYMBOL_GPL(ps5_usbc_dp_disable);

int ps5_usbc_dp_get_state(struct ps5_usbc_state *state)
{
	static struct ps5_usbc_state last;
	static bool last_valid;
	int ret;

	/* Skip the controller result. */
	ret = usbc_query(USBC_GET_DEV_CONN_STATE, 0, sizeof(*state), (u8 *)state);
	if (!ret && enable && (!last_valid || memcmp(state, &last, sizeof(last)))) {
		pr_debug("port state: connected=%u type=%u vconn=%u power=%u mux=%u orientation=%u dp_alt=%u pin=%u hpd=%u\n",
			 state->connected, state->device_type, state->vconn, state->power,
			 state->mux, state->orientation, state->dp_alt, state->pin_assignment,
			 state->hpd);
		last = *state;
		last_valid = true;
	}
	return ret;
}
EXPORT_SYMBOL_GPL(ps5_usbc_dp_get_state);

unsigned int ps5_usbc_dp_lane_count(void)
{
	return dp_lanes == 2 ? 2 : 4;
}
EXPORT_SYMBOL_GPL(ps5_usbc_dp_lane_count);

int ps5_usbc_register_notifier(struct notifier_block *nb)
{
	return blocking_notifier_chain_register(&ps5_usbc_notifiers, nb);
}
EXPORT_SYMBOL_GPL(ps5_usbc_register_notifier);

void ps5_usbc_unregister_notifier(struct notifier_block *nb)
{
	blocking_notifier_chain_unregister(&ps5_usbc_notifiers, nb);
}
EXPORT_SYMBOL_GPL(ps5_usbc_unregister_notifier);

void ps5_usbc_notification_handler(struct icc_msg *msg)
{
	blocking_notifier_call_chain(&ps5_usbc_notifiers, 0, NULL);
}

#define USB_CAP_TYPE_BILLBOARD	0x0d
#define BILLBOARD_MODES		44
#define DP_SVID			0xff01

static int ps5_usbc_billboard_dp_state(const u8 *bos, unsigned int total)
{
	unsigned int off = bos[0];

	while (off + 3 <= total) {
		const u8 *cap = bos + off;
		unsigned int len = cap[0], i;

		if (len < 3 || off + len > total)
			break;
		if (cap[1] == USB_DT_DEVICE_CAPABILITY && cap[2] == USB_CAP_TYPE_BILLBOARD &&
		    len >= BILLBOARD_MODES) {
			for (i = 0; i < cap[4] && i < 32 * 4 &&
			     BILLBOARD_MODES + 4 * (i + 1) <= len; i++) {
				if (get_unaligned_le16(cap + BILLBOARD_MODES + 4 * i) == DP_SVID)
					return (cap[8 + i / 4] >> (2 * (i % 4))) & 3;
			}
		}
		off += len;
	}
	return -1;
}

static DEFINE_SPINLOCK(usbc_pending_lock);
static bool search_pending;
static u16 pending_vid, pending_pid;
static struct device *pending_host;

struct usbc_storage {
	struct device *host;
	struct device *root;
	bool any;
};

static int usbc_storage_on_host(struct usb_device *udev, void *data)
{
	struct usbc_storage *s = data;
	int i, ret;

	if (udev->bus->controller != s->host || !udev->actconfig)
		return 0;
	for (i = 0; i < udev->actconfig->desc.bNumInterfaces; i++) {
		struct usb_interface *intf = udev->actconfig->interface[i];

		if (!intf || intf->cur_altsetting->desc.bInterfaceClass != USB_CLASS_MASS_STORAGE)
			continue;
		s->any = true;
		if (!s->root)
			return -ENODEV;
		ret = disk_uses_device(dev_to_disk(s->root), &udev->dev);
		if (ret)
			return ret;
	}
	return 0;
}

static struct device *usbc_root_disk(void)
{
	struct device *disk = NULL;
	struct task_struct *init;
	struct path root;

	rcu_read_lock();
	init = find_task_by_pid_ns(1, &init_pid_ns);
	if (init)
		get_task_struct(init);
	rcu_read_unlock();
	if (!init)
		return NULL;
	task_lock(init);
	if (init->fs)
		get_fs_root(init->fs, &root);
	else
		root.mnt = NULL;
	task_unlock(init);
	put_task_struct(init);
	if (!root.mnt)
		return NULL;
	if (root.mnt->mnt_sb->s_bdev) {
		disk = disk_to_dev(root.mnt->mnt_sb->s_bdev->bd_disk);
		get_device(disk);
	}
	path_put(&root);
	return disk;
}

#define USBC_MAX_CANDIDATES 24

struct usbc_vendors {
	struct device *host;
	u16 vid[USBC_MAX_CANDIDATES];
	int n;
};

static void usbc_add_vendor(struct usbc_vendors *c, u16 vid)
{
	int i;

	if (!vid || vid == 0x1d6b || c->n == USBC_MAX_CANDIDATES)
		return;
	for (i = 0; i < learned_count; i++)
		if (learned_vid[i] == vid)
			return;
	for (i = 0; i < c->n; i++)
		if (c->vid[i] == vid)
			return;
	c->vid[c->n++] = vid;
}

static int usbc_vendor_on_host(struct usb_device *udev, void *data)
{
	struct usbc_vendors *c = data;

	if (udev->bus->controller == c->host)
		usbc_add_vendor(c, le16_to_cpu(udev->descriptor.idVendor));
	return 0;
}

static int usbc_extra_count(void)
{
	u8 records[USBC_MAX_EXTRA_DEVICES * USBC_DEVICE_RECORD_SIZE];

	return usbc_parse_extra_devices(records);
}

static bool usbc_dp_entered(void)
{
	struct ps5_usbc_state state;
	int i;

	for (i = 0; i < 16; i++) {
		if (!usbc_query(USBC_GET_DEV_CONN_STATE, 0, sizeof(state), (u8 *)&state) &&
		    state.dp_alt == 2)
			return true;
		msleep(250);
	}
	return false;
}

static bool usbc_try(const u16 *vid, int n)
{
	memcpy(trial_vid, vid, n * sizeof(*vid));
	trial_count = n;
	if (usbc_enable_locked())
		return false;
	return usbc_dp_entered();
}

static u16 searched_vid[8];
static int searched_count;

static void usbc_learn_fn(struct work_struct *work)
{
	struct usbc_vendors c = { .host = pending_host };
	u16 vid = pending_vid, pid = pending_pid;
	int room, start, k, i, ret;
	const char *p;

	mutex_lock(&usbc_lock);
	for (i = 0; i < searched_count; i++)
		if (searched_vid[i] == vid)
			goto out;
	if (searched_count < ARRAY_SIZE(searched_vid))
		searched_vid[searched_count++] = vid;

	{
		struct usbc_storage storage = { .host = c.host, .root = usbc_root_disk() };

		ret = usb_for_each_dev(&storage, usbc_storage_on_host);
		put_device(storage.root);
		if (ret) {
			pr_warn("OS disk is on the port or its path is unresolved (%d); skipping DisplayPort\n",
				ret);
			goto out;
		}
		if (storage.any)
			pr_warn("resetting USB storage on the port for DisplayPort\n");
	}

	room = USBC_MAX_EXTRA_DEVICES - usbc_extra_count() - learned_count;
	if (room <= 0) {
		pr_warn("no table room to find the vendor of %04x:%04x\n", vid, pid);
		goto out;
	}
	if (!saved_mode_valid && (enable > 0 || !spcie_is_initialized())) {
		learned_vid[learned_count++] = vid;
		pr_info("learned vendor %04x; applied when the policy starts\n", vid);
		goto out;
	}

	usbc_add_vendor(&c, vid);
	usb_for_each_dev(&c, usbc_vendor_on_host);
	for (p = probe_vendors; p && *p;) {
		unsigned int v;
		int end = 0;

		if (sscanf(p, "%x%n", &v, &end) != 1 || v > 0xffff)
			break;
		usbc_add_vendor(&c, v);
		p += end;
		if (*p != ',')
			break;
		p++;
	}

	for (start = 0; start < c.n; start += room) {
		k = min(room, c.n - start);
		if (!usbc_try(c.vid + start, k))
			continue;

		while (k > 1) {
			int half = k / 2;

			if (usbc_try(c.vid + start, half)) {
				k = half;
			} else {
				start += half;
				k -= half;
			}
		}
		trial_count = 0;
		learned_vid[learned_count++] = c.vid[start];
		ret = usbc_enable_locked();
		if (ret || !usbc_dp_entered()) {
			learned_count--;
			pr_warn("failed to apply PD vendor %04x: %d\n",
				c.vid[start], ret ? ret : -ETIMEDOUT);
			goto restore;
		}
		pr_info("DisplayPort works with PD vendor %04x for %04x:%04x; to keep it, add usbc_dp.extra_device=%04x:0000-ffff\n",
			c.vid[start], vid, pid, c.vid[start]);
		goto out;
	}
	trial_count = 0;
restore:
	ret = usbc_enable_locked();
	if (ret)
		pr_warn("failed to restore partner table: %d\n", ret);
	pr_warn("none of %d vendors starts DisplayPort for %04x:%04x; add its PD identity with usbc_dp.extra_device\n",
		c.n, vid, pid);
out:
	mutex_unlock(&usbc_lock);
	put_device(c.host);
	spin_lock(&usbc_pending_lock);
	pending_host = NULL;
	search_pending = false;
	spin_unlock(&usbc_pending_lock);
}

static DECLARE_DELAYED_WORK(usbc_learn_work, usbc_learn_fn);

/* Wait for hub storage. */
#define USBC_SETTLE_MS 5000

static int usbc_usb_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	struct usb_device *udev = data;
	int state;

	if (action != USB_DEVICE_ADD || !enable || !udev->bos)
		return NOTIFY_DONE;
	state = ps5_usbc_billboard_dp_state((const u8 *)udev->bos->desc,
					    le16_to_cpu(udev->bos->desc->wTotalLength));
	if (state < 0)
		return NOTIFY_DONE;
	dev_info(&udev->dev, "Billboard %04x:%04x reports DisplayPort state %d%s\n",
		 le16_to_cpu(udev->descriptor.idVendor), le16_to_cpu(udev->descriptor.idProduct),
		 state, state == 3 || learn || enable < 0 ? "" :
		 " (try usbc_dp.extra_device=VID:0000-ffff or usbc_dp.learn=1)");
	if (state != 3 && (learn || enable < 0)) {
		spin_lock(&usbc_pending_lock);
		if (search_pending) {
			spin_unlock(&usbc_pending_lock);
			return NOTIFY_OK;
		}
		search_pending = true;
		pending_vid = le16_to_cpu(udev->descriptor.idVendor);
		pending_pid = le16_to_cpu(udev->descriptor.idProduct);
		pending_host = get_device(udev->bus->controller);
		spin_unlock(&usbc_pending_lock);
		queue_delayed_work(system_long_wq, &usbc_learn_work,
				   enable < 0 && !READ_ONCE(learned_count) ?
				   msecs_to_jiffies(USBC_SETTLE_MS) : 0);
	}
	return NOTIFY_OK;
}

static struct notifier_block usbc_usb_nb = {
	.notifier_call = usbc_usb_notify,
};

static int __init usbc_dp_init(void)
{
	usb_register_notify(&usbc_usb_nb);
	return 0;
}
module_init(usbc_dp_init);

MODULE_DESCRIPTION("PlayStation 5 USB-C DisplayPort policy");
MODULE_LICENSE("GPL");
