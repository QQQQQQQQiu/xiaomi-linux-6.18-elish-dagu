// SPDX-License-Identifier: GPL-2.0-only
/*
 * Legacy /dev/qseecom compatibility for the Android 12 dagu vendor TEE stack.
 *
 * The vendor libQSEEComAPI.so (used by the keymaster@4.0 and gatekeeper@1.0
 * HALs) speaks the classic Qualcomm QSEECOM ioctl ABI implemented by the
 * downstream 4.19 drivers/misc/qseecom.c.  Mainline only provides the
 * in-kernel qcom_scm QSEECOM transport (uefisecapp), so this driver bridges
 * the vendor ABI to that transport:
 *
 *   GET_QSEOS_VERSION   -> fixed QSEOS v14 version
 *   LOAD_APP_REQ        -> (cmnlib64 service image) + APP_START SCM call
 *   APP_LOADED_QUERY_REQ-> local app list / APP_LOOKUP SCM call
 *   UNLOAD_APP_REQ      -> APP_SHUTDOWN SCM call
 *   SET_MEM_PARAM_REQ   -> remembers the client shared buffer (informational)
 *   SEND_CMD_REQ        -> TZ_APPS APP_SEND via tzmem bounce buffers
 *
 * LISTENER_REQ (register/receive/respond) implements the downstream
 * qseecomd ss_listener flow: TZ apps (keymaster64 storage callbacks) return
 * QSEOS_RESULT_INCOMPLETE with a listener id, the registered user-space
 * thread is woken via RECEIVE_REQ, answers via SEND_RESP, and the kernel
 * finishes the SCM transaction with TZ_OS_LISTENER_RESPONSE_HANDLER.
 * SEND_MODFD_CMD / key-management ioctls remain unimplemented and return
 * -EOPNOTSUPP with a log line so missing paths stay visible.
 */

#include <linux/kernel.h>
#include <linux/bitops.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/platform_device.h>
#include <linux/dma-buf.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/ioctl.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/io.h>
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/wait.h>
#include <asm/cacheflush.h>
#include <asm/page.h>
#include <linux/elf.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/jiffies.h>
#include <linux/limits.h>
#include <linux/string.h>

#include "dagu_ion_compat.h"

/* Provided by a small source-stage patch to drivers/firmware/qcom/qcom_scm.c */
int qcom_scm_qseecom_raw_call(u32 owner, u32 svc, u32 cmd, u32 arginfo,
			      const u64 *args, unsigned int nargs, u64 *res);
struct qcom_tzmem_pool *qcom_scm_get_tzmem_pool(void);

#define DAGU_QSEECOM_IOC_MAGIC	0x97

/* ---- 4.19 uapi/linux/qseecom.h ABI (subset) ---- */
#define MAX_ION_FD		4
#define MAX_APP_NAME_SIZE	64

enum qseecom_key_management_usage_type {
	QSEOS_KM_USAGE_DISK_ENCRYPTION = 0x01,
	QSEOS_KM_USAGE_FILE_ENCRYPTION = 0x02,
	QSEOS_KM_USAGE_UFS_ICE_DISK_ENCRYPTION = 0x03,
	QSEOS_KM_USAGE_SDCC_ICE_DISK_ENCRYPTION = 0x04,
};

struct qseecom_qseos_version_req {
	__u32 qseos_version;
};

struct qseecom_load_img_req {
	__u32 mdt_len;
	__u32 img_len;
	__s32 ifd_data_fd;
	char img_name[MAX_APP_NAME_SIZE];
	__u32 app_arch;
	__u32 app_id;
};

struct qseecom_qseos_app_load_query {
	char app_name[MAX_APP_NAME_SIZE];
	__u32 app_id;
	__u32 app_arch;
};

struct qseecom_set_sb_mem_param_req {
	__s32 ifd_data_fd;
	void *virt_sb_base;
	__u32 sb_len;
};

struct qseecom_send_cmd_req {
	void *cmd_req_buf;
	__u32 cmd_req_len;
	void *resp_buf;
	__u32 resp_len;
};

struct qseecom_register_listener_req {
	__u32 listener_id;
	__s32 ifd_data_fd;
	void *virt_sb_base;
	__u32 sb_size;
};

struct qseecom_create_key_req {
	unsigned char hash32[32];
	__u32 usage;
};

struct qseecom_wipe_key_req {
	__u32 usage;
	__s32 wipe_key_flag;
};

#define QSEECOM_IOCTL_REGISTER_LISTENER_REQ \
	_IOWR(DAGU_QSEECOM_IOC_MAGIC, 1, struct qseecom_register_listener_req)
#define QSEECOM_IOCTL_UNREGISTER_LISTENER_REQ \
	_IO(DAGU_QSEECOM_IOC_MAGIC, 2)
#define QSEECOM_IOCTL_SEND_CMD_REQ \
	_IOWR(DAGU_QSEECOM_IOC_MAGIC, 3, struct qseecom_send_cmd_req)
#define QSEECOM_IOCTL_LOAD_APP_REQ \
	_IOWR(DAGU_QSEECOM_IOC_MAGIC, 7, struct qseecom_load_img_req)
#define QSEECOM_IOCTL_SET_MEM_PARAM_REQ \
	_IOWR(DAGU_QSEECOM_IOC_MAGIC, 8, struct qseecom_set_sb_mem_param_req)
#define QSEECOM_IOCTL_UNLOAD_APP_REQ \
	_IO(DAGU_QSEECOM_IOC_MAGIC, 9)
#define QSEECOM_IOCTL_GET_QSEOS_VERSION_REQ \
	_IOWR(DAGU_QSEECOM_IOC_MAGIC, 10, struct qseecom_qseos_version_req)
#define QSEECOM_IOCTL_PERF_ENABLE_REQ \
	_IO(DAGU_QSEECOM_IOC_MAGIC, 11)
#define QSEECOM_IOCTL_PERF_DISABLE_REQ \
	_IO(DAGU_QSEECOM_IOC_MAGIC, 12)
#define QSEECOM_IOCTL_APP_LOADED_QUERY_REQ \
	_IOWR(DAGU_QSEECOM_IOC_MAGIC, 15, struct qseecom_qseos_app_load_query)
#define QSEECOM_IOCTL_CREATE_KEY_REQ \
	_IOWR(DAGU_QSEECOM_IOC_MAGIC, 17, struct qseecom_create_key_req)
#define QSEECOM_IOCTL_WIPE_KEY_REQ \
	_IOWR(DAGU_QSEECOM_IOC_MAGIC, 18, struct qseecom_wipe_key_req)
#define QSEECOM_IOCTL_SET_BUS_SCALING_REQ \
	_IOWR(DAGU_QSEECOM_IOC_MAGIC, 23, int)

/* ---- TZ SMC ids (include/soc/qcom/qseecomi.h) ---- */
#define TZ_OWNER_SIP		2
#define TZ_OWNER_TZ_APPS	48
#define TZ_OWNER_QSEE_OS	50
#define TZ_SVC_APP_MGR		1
#define TZ_SVC_INFO		6
#define TZ_SVC_APP_ID_PLACEHOLDER 0

#define TZ_CMD_APP_START	0x01
#define TZ_CMD_APP_SHUTDOWN	0x02
#define TZ_CMD_APP_LOOKUP	0x03
#define TZ_CMD_LOAD_SERVICES_IMAGE 0x07
#define TZ_CMD_APP_SEND		0x01
#define TZ_CMD_APP_SEND_WHITELIST 0x06
#define TZ_CMD_INFO_GET_FEATURE_VERSION 0x03

#define FEATURE_ID_WHITELIST	15
#define MAKE_WHITELIST_VERSION(major, minor, patch) \
	((((major) & 0x3ff) << 22) | (((minor) & 0x3ff) << 12) | \
	 ((patch) & 0xfff))

/* struct sglist_info[4] (struct sglist_info is two u32 fields) */
#define SGLISTINFO_TABLE_SIZE	32

#define QSEOS_RESULT_SUCCESS	0
#define QSEOS_RESULT_INCOMPLETE	1
#define QSEOS_RESULT_BLOCKED_ON_LISTENER 2
#define QSEOS_SCM_RES_APP_ID	0xEE01
#define QSEOS_VERSION_TZ	0x1402000

/* SCM arginfo encoding (drivers/firmware/qcom/qcom_scm.h) */
#define DAGU_SCM_VAL	0
#define DAGU_SCM_RO	1
#define DAGU_SCM_RW	2
#define DAGU_SCM_ARGS_IMPL(num, a, b, c, d, e, f, g, h, i, j, ...) (\
	(((a) & 0x3) << 4) | (((b) & 0x3) << 6) | \
	(((c) & 0x3) << 8) | (((d) & 0x3) << 10) | \
	(((e) & 0x3) << 12) | (((f) & 0x3) << 14) | \
	(((g) & 0x3) << 16) | (((h) & 0x3) << 18) | \
	(((i) & 0x3) << 20) | (((j) & 0x3) << 22) | \
	((num) & 0xf))
#define DAGU_SCM_ARGS(...) \
	DAGU_SCM_ARGS_IMPL(__VA_ARGS__, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)

struct qs_app {
	struct list_head node;
	u32 app_id;
	u32 refcnt;
	u32 arch;
	char name[MAX_APP_NAME_SIZE];
};

struct qs_client {
	u32 app_id;
	u32 arch;
	char name[MAX_APP_NAME_SIZE];
	struct dma_buf *sb;
	bool sb_set;
	u64 sb_uva;
	phys_addr_t sb_phys;
	void *sb_vaddr;
	size_t sb_size;
	/* sglistinfo table passed to TZ on the whitelist SEND_DATA command */
	void *sg_tbl;
	phys_addr_t sg_tbl_phys;
	/* tzmem bounce buffer used for SEND_CMD req/rsp */
	void *bounce;
	phys_addr_t bounce_phys;
	size_t bounce_size;
	/* listener registered through this fd */
	u32 listener_id;
	bool abort;
};

static LIST_HEAD(qs_apps);
static DEFINE_MUTEX(qs_lock);
static struct qcom_tzmem_pool *qs_pool;
static bool qs_cmnlib64_loaded;
static bool qs_cmnlib32_loaded;
static bool qs_whitelist_supported;
static u32 qs_whitelist_version;
static struct device *qs_dev;

static int qs_scm(u32 owner, u32 svc, u32 cmd, u32 arginfo,
		  const u64 *args, unsigned int nargs, u64 *res)
{
	return qcom_scm_qseecom_raw_call(owner, svc, cmd, arginfo, args,
					 nargs, res);
}

/*
 * Query a TZ "feature version" (TZ_OWNER_SIP / TZ_SVC_INFO / cmd 3).
 * Downstream qseecom uses this with FEATURE_ID_WHITELIST to decide whether
 * SEND_DATA must carry the sglistinfo table (QSEOS_CLIENT_SEND_DATA_COMMAND_
 * WHITELIST, SMC cmd 0x06) instead of the legacy 5-argument form (cmd 0x01).
 */
static int qs_query_feature(u32 feature, u32 *version)
{
	u64 args[1] = { feature };
	u64 res[3] = {};
	int ret;

	ret = qs_scm(TZ_OWNER_SIP, TZ_SVC_INFO,
		     TZ_CMD_INFO_GET_FEATURE_VERSION,
		     DAGU_SCM_ARGS(1, DAGU_SCM_VAL), args, 1, res);
	if (ret) {
		pr_warn("qseecom: feature %u query smc failed: %d\n",
			feature, ret);
		return ret;
	}
	*version = (u32)res[0];
	pr_err("qseecom: feature %u version=0x%x (raw %llx/%llx/%llx)\n",
		feature, *version, res[0], res[1], res[2]);
	return 0;
}

/*
 * Debug capture channel that does not rely on the ramoops console text.
 * Every SEND_CMD attempt is copied verbatim (request before the SMC call,
 * response after it) into a dedicated no-map reserved-memory carveout at
 * 0x86200000 (1MB inside the stock no-map pil_camera_region, 5MB).  Both
 * the 6.18 and the TWRP 7.0 kernels reserve that region and never touch it
 * during a boot that stops before the camera stack (the area reads back as
 * zeros across TWRP boots), while /dev/mem in TWRP can map it.  The region
 * is written through a cacheable mapping and explicitly cleaned to the
 * point of coherency, so it survives a reset and can be read back from
 * TWRP via /dev/mem even when the Android boot fails early.  Each record
 * carries a magic and a CRC32 so the host side can reject torn records.
 */
#define DAGU_DUMP_BASE		0x086200000ULL
#define DAGU_DUMP_SIZE		0x00100000
#define DAGU_DUMP_NR		256
#define DAGU_DUMP_STRIDE	2048
#define DAGU_DUMP_DATA_MAX	768
#define DAGU_DUMP_MAGIC		0x44475550u /* "DGUP" */

struct dagu_dump_rec {
	u32 magic;
	u32 seq;
	u64 req_phys;
	u64 rsp_phys;
	u32 cmd;
	u32 rsp0;
	s32 smc_ret;
	u32 res0;
	u32 res1;
	u32 res2;
	u32 req_len;
	u32 rsp_len;
	u32 req_off;
	u32 rsp_off;
	u32 wl;
	u32 sb_size;
	u32 h_cfu;
	u32 h_sbv;
	u32 h_after;
	u32 app_id;
	u32 reserved[2];
	u8 req[DAGU_DUMP_DATA_MAX];
	u8 rsp[DAGU_DUMP_DATA_MAX];
	u32 crc;
};

static void *qs_dump_map;
static struct dagu_dump_rec *qs_dump_rec;
static DEFINE_MUTEX(qs_dump_lock);
static u32 qs_dump_seq;

static u32 qs_fnv(const void *p, size_t len)
{
	const u8 *d = p;
	u32 h = 2166136261u;

	while (len--) {
		h ^= *d++;
		h *= 16777619u;
	}
	return h;
}

static struct dagu_dump_rec *qs_dump_prep(struct qs_client *c, u32 req_off,
					  u32 rsp_off, u32 req_len,
					  u32 rsp_len, phys_addr_t req_phys,
					  phys_addr_t rsp_phys, bool wl)
{
	struct dagu_dump_rec *r = qs_dump_rec;
	u8 *rq = (u8 *)c->bounce + req_off;

	if (!r)
		return NULL;
	mutex_lock(&qs_dump_lock);
	memset(r, 0, sizeof(*r));
	r->req_phys = req_phys;
	r->rsp_phys = rsp_phys;
	r->req_len = req_len;
	r->rsp_len = rsp_len;
	r->req_off = req_off;
	r->rsp_off = rsp_off;
	r->wl = wl;
	r->sb_size = c->sb_size;
	r->app_id = c->app_id;
	r->cmd = req_len >= 4 ? *(u32 *)rq : 0;
	r->h_cfu = qs_fnv(rq, req_len);
	r->h_sbv = qs_fnv((u8 *)c->sb_vaddr + req_off, req_len);
	memcpy(r->req, rq, min_t(u32, req_len, DAGU_DUMP_DATA_MAX));
	return r;
}

static void qs_dump_emit(struct dagu_dump_rec *r)
{
	u32 seq = ++qs_dump_seq;

	r->seq = seq;
	r->magic = DAGU_DUMP_MAGIC;
	r->crc = crc32_le(~0u, (u8 *)r, offsetof(struct dagu_dump_rec, crc));
	if (qs_dump_map) {
		u8 *dst = (u8 *)qs_dump_map +
			  (seq % DAGU_DUMP_NR) * DAGU_DUMP_STRIDE;

		memcpy(dst, r, DAGU_DUMP_STRIDE);
		dcache_clean_poc((unsigned long)dst,
				 (unsigned long)dst + DAGU_DUMP_STRIDE);
	}
}

static void qs_dump_finish(struct dagu_dump_rec *r, int ret, const u64 *res,
			   u8 *rsp_src, u32 rsp_len, u8 *req_src, u32 req_len)
{
	if (!r)
		return;
	r->smc_ret = ret;
	r->res0 = (u32)res[0];
	r->res1 = (u32)res[1];
	r->res2 = (u32)res[2];
	r->rsp0 = rsp_len >= 4 ? *(u32 *)rsp_src : 0;
	r->h_after = qs_fnv(req_src, req_len);
	memcpy(r->rsp, rsp_src, min_t(u32, rsp_len, DAGU_DUMP_DATA_MAX));
	qs_dump_emit(r);
	mutex_unlock(&qs_dump_lock);
}

/*
 * Listener support, ported from the downstream qseecom.c (4.19) flow that
 * qseecomd relies on for its ss_listener (RPMB / secure storage proxy):
 *  - REGISTER_LISTENER: SCM TZ_OS_REGISTER_LISTENER (QSEE_OS svc 2 cmd 0x06,
 *    fallback 0x01) with [listener_id, sb_phys, sb_len];
 *  - on SEND_DATA the TZ may answer QSEOS_RESULT_INCOMPLETE with the listener
 *    id in res[2]: wake the registered thread (RECEIVE_REQ poller), wait for
 *    SEND_RESP, then complete the SCM with TZ_OS_LISTENER_RESPONSE_HANDLER
 *    (cmd 0x05/whitelist with sglistinfo, else cmd 0x03);
 *  - RECEIVE_REQ blocks the user thread until a request arrives, SEND_RESP
 *    flags completion.
 */
#define TZ_SVC_LISTENER		2
#define QSEOS_LISTENER_RSP_CMD		0x03
#define QSEOS_LISTENER_RSP_CMD_WL	0x05

struct qs_listener {
	struct list_head list;
	u32 id;
	struct dma_buf *sb;
	phys_addr_t sb_phys;
	void *sb_vaddr;
	size_t sb_size;
	u64 user_sb_uva;
	void *sg_tbl;
	phys_addr_t sg_tbl_phys;
	bool rcv_req_flag;
	bool send_resp_flag;
	bool abort;
	wait_queue_head_t rcv_wq;
};

static LIST_HEAD(qs_listeners);
static DEFINE_MUTEX(qs_listener_lock);
static DECLARE_WAIT_QUEUE_HEAD(qs_send_resp_wq);

static struct qs_listener *qs_find_listener(u32 id)
{
	struct qs_listener *l;

	lockdep_assert_held(&qs_listener_lock);
	list_for_each_entry(l, &qs_listeners, list)
		if (l->id == id)
			return l;
	return NULL;
}

static int qs_complete_listeners(struct qs_client *c, u64 *res)
{
	while (res[0] == QSEOS_RESULT_INCOMPLETE ||
	       res[0] == QSEOS_RESULT_BLOCKED_ON_LISTENER) {
		struct qs_listener *l;
		u32 lstnr = (u32)res[2];
		u64 args[4];
		u64 nres[3] = {};
		int r;

		mutex_lock(&qs_listener_lock);
		l = qs_find_listener(lstnr);
		mutex_unlock(&qs_listener_lock);
		if (!l) {
			pr_err("qseecom: TZ wants listener %u, none registered\n",
			       lstnr);
			return -EIO;
		}
		pr_err("qseecom: listener %u request for app %u (res=%llu/%llx/%llx)\n",
		       lstnr, c->app_id, res[0], res[1], res[2]);

		l->rcv_req_flag = 1;
		wake_up_interruptible(&l->rcv_wq);
		r = wait_event_interruptible(qs_send_resp_wq,
					     l->send_resp_flag || c->abort ||
					     l->abort);
		l->send_resp_flag = 0;
		if (r || c->abort || l->abort)
			return -EIO;

		args[0] = lstnr;
		args[1] = QSEOS_RESULT_SUCCESS;
		if (qs_whitelist_supported && l->sg_tbl) {
			memset(l->sg_tbl, 0, SGLISTINFO_TABLE_SIZE);
			args[2] = l->sg_tbl_phys;
			args[3] = SGLISTINFO_TABLE_SIZE;
			r = qs_scm(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER,
				   QSEOS_LISTENER_RSP_CMD_WL,
				   DAGU_SCM_ARGS(4, DAGU_SCM_VAL, DAGU_SCM_VAL,
						 DAGU_SCM_RW, DAGU_SCM_VAL),
				   args, 4, nres);
		} else {
			r = qs_scm(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER,
				   QSEOS_LISTENER_RSP_CMD,
				   DAGU_SCM_ARGS(2, DAGU_SCM_VAL, DAGU_SCM_VAL),
				   args, 2, nres);
		}
		if (r) {
			pr_err("qseecom: listener rsp scm failed %d\n", r);
			return r;
		}
		pr_err("qseecom: listener %u completed res=%llu/%llx/%llx\n",
		       lstnr, nres[0], nres[1], nres[2]);
		res[0] = nres[0];
		res[1] = nres[1];
		res[2] = nres[2];
	}
	return 0;
}

static void qs_listener_destroy_locked(struct qs_client *c)
{
	struct qs_listener *l;

	lockdep_assert_held(&qs_listener_lock);
	if (!c->listener_id)
		return;
	l = qs_find_listener(c->listener_id);
	if (l) {
		u64 args[1];
		u64 res[3] = {};

		l->abort = 1;
		wake_up_interruptible_all(&l->rcv_wq);
		wake_up_interruptible_all(&qs_send_resp_wq);
		list_del(&l->list);
		args[0] = l->id;
		qs_scm(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x02,
		       DAGU_SCM_ARGS(1, DAGU_SCM_VAL), args, 1, res);
		if (l->sg_tbl)
			qcom_tzmem_free(l->sg_tbl);
		dma_buf_put(l->sb);
		kfree(l);
		pr_err("qseecom: listener %u unregistered\n", c->listener_id);
	}
	c->listener_id = 0;
}

static int qs_send_cmd_scm(struct qs_client *c, bool whitelist,
			   phys_addr_t req_phys, u32 req_len,
			   phys_addr_t rsp_phys, u32 rsp_len, u64 *res_out)
{
	u64 args[7];
	u64 res[3] = {};
	u32 arginfo;
	unsigned int nargs;
	int ret;

	args[0] = c->app_id;
	args[1] = req_phys;
	args[2] = req_len;
	args[3] = rsp_phys;
	args[4] = rsp_len;
	if (whitelist) {
		args[5] = c->sg_tbl_phys;
		args[6] = SGLISTINFO_TABLE_SIZE;
		arginfo = DAGU_SCM_ARGS(7, DAGU_SCM_VAL, DAGU_SCM_RW,
					DAGU_SCM_VAL, DAGU_SCM_RW,
					DAGU_SCM_VAL, DAGU_SCM_RW,
					DAGU_SCM_VAL);
		nargs = 7;
	} else {
		arginfo = DAGU_SCM_ARGS(5, DAGU_SCM_VAL, DAGU_SCM_RW,
					DAGU_SCM_VAL, DAGU_SCM_RW,
					DAGU_SCM_VAL);
		nargs = 5;
	}
	ret = qs_scm(TZ_OWNER_TZ_APPS, TZ_SVC_APP_ID_PLACEHOLDER,
		     whitelist ? TZ_CMD_APP_SEND_WHITELIST : TZ_CMD_APP_SEND,
		     arginfo, args, nargs, res);
	res_out[0] = res[0];
	res_out[1] = res[1];
	res_out[2] = res[2];
	pr_err("qseecom: SEND_CMD[%s] app=%u req=%pa+%u rsp=%pa+%u sg=%pa+%u smc_ret=%d res=%llu/%llx/%llx\n",
		whitelist ? "wl" : "legacy", c->app_id,
		&req_phys, req_len, &rsp_phys, rsp_len,
		&c->sg_tbl_phys, whitelist ? (u32)SGLISTINFO_TABLE_SIZE : 0,
		ret, res[0], res[1], res[2]);
	return ret;
}

static int qs_read_file(const char *path, void **out, size_t *out_size)
{
	struct file *f;
	loff_t pos = 0;
	ssize_t n;
	size_t cap, len = 0;
	char *buf;
	int ret = 0;

	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f))
		return PTR_ERR(f);

	cap = i_size_read(file_inode(f));
	if (cap == 0 || cap > SZ_32M) {
		ret = -EINVAL;
		goto out_close;
	}
	buf = kvmalloc(cap, GFP_KERNEL);
	if (!buf) {
		ret = -ENOMEM;
		goto out_close;
	}
	while (len < cap) {
		n = kernel_read(f, buf + len, cap - len, &pos);
		if (n < 0) {
			ret = n;
			goto out_free;
		}
		if (n == 0)
			break;
		len += n;
	}
	*out = buf;
	*out_size = len;
out_close:
	filp_close(f, NULL);
	return ret;
out_free:
	kvfree(buf);
	filp_close(f, NULL);
	return ret;
}

static int qs_read_fw(const char *file, void **out, size_t *out_size)
{
	static const char *const dirs[] = {
		"/vendor/firmware",
		"/vendor/firmware_mnt/image",
		"/lib/firmware",
	};
	char path[192];
	int i, ret = -ENOENT;

	for (i = 0; i < ARRAY_SIZE(dirs); i++) {
		snprintf(path, sizeof(path), "%s/%s", dirs[i], file);
		ret = qs_read_file(path, out, out_size);
		if (!ret)
			return 0;
	}
	return ret;
}

/*
 * Load a TZ service image (cmnlib/cmnlib64) the way downstream qseecom.c
 * does: concatenate <name>.mdt and <name>.b00..b0N and hand the contiguous
 * buffer to TZ via QSEOS_LOAD_SERV_IMAGE_COMMAND.
 */
static int qs_read_seg(const char *name, unsigned int idx, u8 **out,
		       size_t *out_len)
{
	char fname[96];

	snprintf(fname, sizeof(fname), "%s.b%02u", name, idx);
	return qs_read_fw(fname, (void **)out, out_len);
}

static int qs_load_service_image(const char *name)
{
	u8 *mdt = NULL, *img = NULL, *seg = NULL;
	size_t mdt_len = 0, total = 0, seg_len = 0, off;
	struct elf64_hdr *eh;
	struct elf32_hdr *eh32;
	unsigned int nseg, i, arch;
	char fname[96];
	void *tzbuf = NULL;
	phys_addr_t phys;
	u64 args[3], res[3] = {};
	int ret;

	snprintf(fname, sizeof(fname), "%s.mdt", name);
	ret = qs_read_fw(fname, (void **)&mdt, &mdt_len);
	if (ret) {
		pr_err("qseecom: cannot read %s (%d)\n", fname, ret);
		return ret;
	}
	if (mdt_len < 16 || memcmp(mdt, ELFMAG, SELFMAG) != 0) {
		pr_err("qseecom: %s is not an ELF image\n", fname);
		ret = -EINVAL;
		goto out;
	}
	arch = mdt[EI_CLASS];
	if (arch == ELFCLASS64) {
		eh = (struct elf64_hdr *)mdt;
		nseg = eh->e_phnum;
	} else {
		eh32 = (struct elf32_hdr *)mdt;
		nseg = eh32->e_phnum;
	}
	if (nseg == 0 || nseg > 32) {
		pr_err("qseecom: %s has bogus e_phnum %u\n", fname, nseg);
		ret = -EINVAL;
		goto out;
	}

	total = mdt_len;
	for (i = 0; i < nseg; i++) {
		ret = qs_read_seg(name, i, &seg, &seg_len);
		if (ret) {
			pr_err("qseecom: cannot read %s.b%02u (%d)\n",
			       name, i, ret);
			goto out;
		}
		total += seg_len;
		kvfree(seg);
		seg = NULL;
	}

	img = kvmalloc(total, GFP_KERNEL);
	if (!img) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy(img, mdt, mdt_len);
	off = mdt_len;
	for (i = 0; i < nseg; i++) {
		ret = qs_read_seg(name, i, &seg, &seg_len);
		if (ret)
			goto out;
		memcpy(img + off, seg, seg_len);
		off += seg_len;
		kvfree(seg);
		seg = NULL;
	}

	tzbuf = qcom_tzmem_alloc(qs_pool, total, GFP_KERNEL);
	if (!tzbuf) {
		pr_err("qseecom: tzmem alloc failed for %s (%zu bytes)\n",
		       name, total);
		ret = -ENOMEM;
		goto out;
	}
	memcpy(tzbuf, img, total);
	wmb();
	phys = qcom_tzmem_to_phys(tzbuf);

	args[0] = mdt_len;
	args[1] = total;
	args[2] = phys;
	ret = qs_scm(TZ_OWNER_QSEE_OS, TZ_SVC_APP_MGR,
		     TZ_CMD_LOAD_SERVICES_IMAGE,
		     DAGU_SCM_ARGS(3, DAGU_SCM_VAL, DAGU_SCM_VAL, DAGU_SCM_VAL),
		     args, 3, res);
	pr_err("qseecom: load service %s (%zu bytes, mdt %zu) ret=%d result=%llu type=%llx data=%llx\n",
		name, total, mdt_len, ret, res[0], res[1], res[2]);
	if (!ret && res[0] != QSEOS_RESULT_SUCCESS)
		ret = -EIO;
	qcom_tzmem_free(tzbuf);
out:
	if (seg)
		kvfree(seg);
	kvfree(img);
	kvfree(mdt);
	return ret;
}

static int qs_app_lookup_scm(const char *name, u32 *app_id)
{
	void *tzbuf;
	phys_addr_t phys;
	u64 args[2], res[3] = {};
	size_t len = strlen(name);
	int ret;

	tzbuf = qcom_tzmem_alloc(qs_pool, MAX_APP_NAME_SIZE, GFP_KERNEL);
	if (!tzbuf)
		return -ENOMEM;
	memset(tzbuf, 0, MAX_APP_NAME_SIZE);
	memcpy(tzbuf, name, min(len, (size_t)MAX_APP_NAME_SIZE - 1));
	wmb();
	phys = qcom_tzmem_to_phys(tzbuf);

	args[0] = phys;
	args[1] = len;
	ret = qs_scm(TZ_OWNER_QSEE_OS, TZ_SVC_APP_MGR, TZ_CMD_APP_LOOKUP,
		     DAGU_SCM_ARGS(2, DAGU_SCM_RW, DAGU_SCM_VAL),
		     args, 2, res);
	qcom_tzmem_free(tzbuf);
	pr_err("qseecom: APP_LOOKUP '%s' (len %zu) ret=%d result=%llu type=%llx data=%llx\n",
		name, len, ret, res[0], res[1], res[2]);
	if (ret)
		return ret;
	if (res[0] == 0xFFFFFFFFull) {	/* QSEOS_RESULT_FAILURE */
		*app_id = 0;
		return 0;
	}
	if (res[0] != QSEOS_RESULT_SUCCESS || res[1] != QSEOS_SCM_RES_APP_ID)
		return -EIO;
	*app_id = (u32)res[2];
	return 0;
}

static int qs_load_app_image(const struct qseecom_load_img_req *req, u32 *app_id)
{
	struct dagu_ion_info info;
	struct dma_buf *dmabuf;
	void *tzbuf;
	phys_addr_t phys;
	u64 args[3], res[3] = {};
	int ret;

	dmabuf = dma_buf_get(req->ifd_data_fd);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);
	ret = dagu_ion_get_info(dmabuf, &info);
	if (ret) {
		pr_err("qseecom: fd %d is not a dagu-ion buffer\n",
		       req->ifd_data_fd);
		dma_buf_put(dmabuf);
		return ret;
	}
	if (req->img_len > info.size || req->mdt_len > req->img_len) {
		pr_err("qseecom: bad image sizes mdt=%u img=%u buf=%zu\n",
		       req->mdt_len, req->img_len, info.size);
		dma_buf_put(dmabuf);
		return -EINVAL;
	}

	tzbuf = qcom_tzmem_alloc(qs_pool, PAGE_ALIGN(req->img_len), GFP_KERNEL);
	if (!tzbuf) {
		pr_err("qseecom: tzmem alloc %u bytes failed\n", req->img_len);
		dma_buf_put(dmabuf);
		return -ENOMEM;
	}
	memcpy(tzbuf, info.vaddr, req->img_len);
	wmb();
	phys = qcom_tzmem_to_phys(tzbuf);
	dma_buf_put(dmabuf);

	args[0] = req->mdt_len;
	args[1] = req->img_len;
	args[2] = phys;
	ret = qs_scm(TZ_OWNER_QSEE_OS, TZ_SVC_APP_MGR, TZ_CMD_APP_START,
		     DAGU_SCM_ARGS(3, DAGU_SCM_VAL, DAGU_SCM_VAL, DAGU_SCM_VAL),
		     args, 3, res);
	qcom_tzmem_free(tzbuf);
	pr_err("qseecom: APP_START %s (%u bytes) ret=%d result=%llu type=%llx data=%llx\n",
		req->img_name, req->img_len, ret, res[0], res[1], res[2]);
	if (ret)
		return ret;
	if (res[0] != QSEOS_RESULT_SUCCESS)
		return -EIO;
	*app_id = (u32)res[2];
	return 0;
}

static int qs_unload_app_image(u32 app_id)
{
	u64 args[1] = { app_id };
	u64 res[3] = {};
	int ret;

	ret = qs_scm(TZ_OWNER_QSEE_OS, TZ_SVC_APP_MGR, TZ_CMD_APP_SHUTDOWN,
		     DAGU_SCM_ARGS(1, DAGU_SCM_VAL), args, 1, res);
	pr_err("qseecom: APP_SHUTDOWN id=%u ret=%d result=%llu\n",
		app_id, ret, res[0]);
	return ret;
}

static int qs_do_load_app(struct qs_client *c, struct qseecom_load_img_req *req)
{
	struct qs_app *app;
	u32 app_id = 0;
	int ret;

	req->img_name[MAX_APP_NAME_SIZE - 1] = '\0';

	list_for_each_entry(app, &qs_apps, node) {
		if (!strcmp(app->name, req->img_name)) {
			if (app->refcnt == U32_MAX)
				return -EINVAL;
			app->refcnt++;
			req->app_id = app->app_id;
			c->app_id = app->app_id;
			c->arch = app->arch;
			strscpy(c->name, app->name, sizeof(c->name));
			pr_debug("qseecom: %s already loaded id=%u\n",
				 app->name, app->app_id);
			return 0;
		}
	}

	if (req->app_arch == ELFCLASS64 && !qs_cmnlib64_loaded) {
		ret = qs_load_service_image("cmnlib64");
		if (ret)
			pr_warn("qseecom: cmnlib64 load failed (%d), continuing\n",
				ret);
		else
			qs_cmnlib64_loaded = true;
	} else if (req->app_arch == ELFCLASS32 && !qs_cmnlib32_loaded) {
		ret = qs_load_service_image("cmnlib");
		if (ret)
			pr_warn("qseecom: cmnlib load failed (%d), continuing\n",
				ret);
		else
			qs_cmnlib32_loaded = true;
	}

	ret = qs_load_app_image(req, &app_id);
	if (ret)
		return ret;

	app = kzalloc(sizeof(*app), GFP_KERNEL);
	if (!app)
		return -ENOMEM;
	app->app_id = app_id;
	app->refcnt = 1;
	app->arch = req->app_arch;
	strscpy(app->name, req->img_name, sizeof(app->name));
	list_add_tail(&app->node, &qs_apps);

	req->app_id = app_id;
	c->app_id = app_id;
	c->arch = req->app_arch;
	strscpy(c->name, app->name, sizeof(c->name));
	pr_err("qseecom: loaded app %s id=%u arch=%u\n",
		app->name, app->app_id, app->arch);
	return 0;
}

static int qs_do_unload_app(struct qs_client *c)
{
	struct qs_app *app, *tmp;

	if (!c->app_id)
		return 0;
	mutex_lock(&qs_lock);
	list_for_each_entry_safe(app, tmp, &qs_apps, node) {
		if (app->app_id != c->app_id)
			continue;
		if (app->refcnt > 1) {
			app->refcnt--;
			break;
		}
		qs_unload_app_image(app->app_id);
		list_del(&app->node);
		kfree(app);
		break;
	}
	mutex_unlock(&qs_lock);
	c->app_id = 0;
	return 0;
}

static long qs_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct qs_client *c = filp->private_data;
	void __user *argp = (void __user *)arg;
	long ret = 0;

	switch (cmd) {
	case QSEECOM_IOCTL_GET_QSEOS_VERSION_REQ: {
		struct qseecom_qseos_version_req req;

		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		req.qseos_version = QSEOS_VERSION_TZ;
		if (copy_to_user(argp, &req, sizeof(req)))
			return -EFAULT;
		return 0;
	}
	case QSEECOM_IOCTL_LOAD_APP_REQ: {
		struct qseecom_load_img_req req;

		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		mutex_lock(&qs_lock);
		ret = qs_do_load_app(c, &req);
		mutex_unlock(&qs_lock);
		if (ret) {
			pr_err("qseecom: LOAD_APP %s failed: %ld\n",
			       req.img_name, ret);
			return ret;
		}
		if (copy_to_user(argp, &req, sizeof(req)))
			return -EFAULT;
		return 0;
	}
	case QSEECOM_IOCTL_APP_LOADED_QUERY_REQ: {
		struct qseecom_qseos_app_load_query req;
		struct qs_app *app;
		u32 app_id = 0;

		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		req.app_name[MAX_APP_NAME_SIZE - 1] = '\0';
		mutex_lock(&qs_lock);
		list_for_each_entry(app, &qs_apps, node) {
			if (!strcmp(app->name, req.app_name)) {
				app_id = app->app_id;
				req.app_arch = app->arch;
				break;
			}
		}
		if (!app_id) {
			if (qs_app_lookup_scm(req.app_name, &app_id))
				app_id = 0;
		}
		mutex_unlock(&qs_lock);
		req.app_id = app_id;
		if (app_id) {
			c->app_id = app_id;
			c->arch = req.app_arch;
			strscpy(c->name, req.app_name, sizeof(c->name));
		}
		pr_err("qseecom: APP_LOADED_QUERY '%s' -> app_id=%u arch=%u\n",
			req.app_name, app_id, req.app_arch);
		if (copy_to_user(argp, &req, sizeof(req)))
			return -EFAULT;
		/*
		 * Legacy libQSEEComAPI ABI: a zero ioctl return means "app not
		 * loaded"; an already-loaded app must return -1 with errno=EEXIST
		 * (the downstream driver ends qseecom_query_app_loaded() with
		 * ret = -EEXIST after copying the app_id back to userspace).
		 */
		return app_id ? -EEXIST : 0;
	}
	case QSEECOM_IOCTL_UNLOAD_APP_REQ:
		mutex_lock(&qs_lock);
		ret = qs_do_unload_app(c);
		mutex_unlock(&qs_lock);
		return ret;
	case QSEECOM_IOCTL_SET_MEM_PARAM_REQ: {
		struct qseecom_set_sb_mem_param_req req;
		struct dma_buf *dmabuf;
		struct dagu_ion_info info;

		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		if (req.ifd_data_fd < 0)
			return -EINVAL;
		dmabuf = dma_buf_get(req.ifd_data_fd);
		if (IS_ERR(dmabuf))
			return PTR_ERR(dmabuf);
		ret = dagu_ion_get_info(dmabuf, &info);
		if (ret) {
			dma_buf_put(dmabuf);
			return ret;
		}
		if (c->sb)
			dma_buf_put(c->sb);
		c->sb = dmabuf;
		c->sb_set = true;
		c->sb_uva = (u64)(uintptr_t)req.virt_sb_base;
		c->sb_phys = info.phys;
		c->sb_vaddr = info.vaddr;
		c->sb_size = req.sb_len ? req.sb_len : info.size;
		pr_err("qseecom: SET_MEM_PARAM fd=%d uva=%llx phys=%pa len=%zu\n",
			 req.ifd_data_fd, c->sb_uva, &c->sb_phys, c->sb_size);
		return 0;
	}
	case QSEECOM_IOCTL_SEND_CMD_REQ: {
		struct qseecom_send_cmd_req req;
		u64 req_uva, rsp_uva, sb_end;
		u32 req_off, rsp_off;
		phys_addr_t req_phys, rsp_phys;
		u64 res[3] = {}, res2[3] = {};
		bool wl;

		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		if (!c->app_id) {
			pr_err("qseecom: SEND_CMD without loaded app\n");
			return -EINVAL;
		}
		if (!c->sb_set || !c->sb_uva || !c->sb_phys || !c->sb_size) {
			pr_err("qseecom: SEND_CMD without shared buffer\n");
			return -EINVAL;
		}
		if (!req.cmd_req_len || !req.resp_len || !req.cmd_req_buf ||
		    !req.resp_buf) {
			pr_err("qseecom: SEND_CMD bad buffer/len\n");
			return -EINVAL;
		}
		if ((u64)req.cmd_req_len + req.resp_len > c->sb_size) {
			pr_err("qseecom: SEND_CMD len %u+%u > sb %zu\n",
			       req.cmd_req_len, req.resp_len, c->sb_size);
			return -ENOMEM;
		}
		req_uva = (u64)(uintptr_t)req.cmd_req_buf;
		rsp_uva = (u64)(uintptr_t)req.resp_buf;
		sb_end = c->sb_uva + c->sb_size;
		if (req_uva < c->sb_uva || req_uva + req.cmd_req_len > sb_end ||
		    rsp_uva < c->sb_uva || rsp_uva + req.resp_len > sb_end) {
			pr_err("qseecom: SEND_CMD buffer outside sb (uva %llx/%llx sb %llx+%zu)\n",
			       req_uva, rsp_uva, c->sb_uva, c->sb_size);
			return -EINVAL;
		}
		req_off = (u32)(req_uva - c->sb_uva);
		rsp_off = (u32)(rsp_uva - c->sb_uva);

		/*
		 * Bounce request/response through tzmem memory owned by the
		 * kernel: copy_from_user() gives us a coherent view of what the
		 * HAL wrote (the legacy ION mapping may be write-combining and
		 * not flushed before the SMC), and TZ then parses memory that is
		 * definitely TZ-accessible.  This mirrors the mainline QSEECOM
		 * app_send contract (buffers must be qcom_tzmem memory).
		 */
		if (!c->bounce || c->bounce_size < c->sb_size) {
			if (c->bounce)
				qcom_tzmem_free(c->bounce);
			c->bounce_size = PAGE_ALIGN(c->sb_size);
			c->bounce = qcom_tzmem_alloc(qs_pool, c->bounce_size,
						     GFP_KERNEL);
			if (!c->bounce) {
				c->bounce_phys = 0;
				c->bounce_size = 0;
				pr_err("qseecom: SEND_CMD bounce alloc %zu failed\n",
				       c->sb_size);
				return -ENOMEM;
			}
			c->bounce_phys = qcom_tzmem_to_phys(c->bounce);
		}
		if (!c->bounce || !c->bounce_phys)
			return -ENOMEM;
		memset(c->bounce, 0, c->bounce_size);
		if (copy_from_user((u8 *)c->bounce + req_off,
				   (const void __user *)req_uva,
				   req.cmd_req_len))
			return -EFAULT;
		mb();
		req_phys = c->bounce_phys + req_off;
		rsp_phys = c->bounce_phys + rsp_off;

		/*
		 * The whitelist SEND_DATA command takes an extra sglistinfo
		 * table in TZ memory (zeroed for plain send_cmd, exactly like
		 * downstream qseecom).  Allocate it lazily per client.
		 */
		if (!c->sg_tbl) {
			c->sg_tbl = qcom_tzmem_alloc(qs_pool, SGLISTINFO_TABLE_SIZE,
						     GFP_KERNEL);
			if (c->sg_tbl) {
				memset(c->sg_tbl, 0, PAGE_SIZE);
				c->sg_tbl_phys = qcom_tzmem_to_phys(c->sg_tbl);
			}
		}
		if (!c->sg_tbl || !c->sg_tbl_phys)
			pr_warn("qseecom: SEND_CMD no sglistinfo table\n");

		/* Experiment: force legacy 5-argument SEND_DATA (cmd=0x01), the
		 * transport proven by the elish 6.18 port for keymaster64 on this
		 * SM8250 TZ.  Whitelist 7-arg (cmd=0x06) made TZ accept the SCM but
		 * keymaster begin() still failed with KM_ERROR_INCOMPATIBLE_BLOCK_MODE(-8).
		 */
		wl = false;
		{
			struct dagu_dump_rec *dr;

			dr = qs_dump_prep(c, req_off, rsp_off, req.cmd_req_len,
					  req.resp_len, req_phys, rsp_phys, wl);
			ret = qs_send_cmd_scm(c, wl, req_phys, req.cmd_req_len,
					      rsp_phys, req.resp_len, res);
			dma_rmb();
			qs_dump_finish(dr, ret, res,
				       (u8 *)c->bounce + rsp_off, req.resp_len,
				       (u8 *)c->bounce + req_off,
				       req.cmd_req_len);
			pr_err("qseecom: SEND_CMD[%s] app=%u req=%u rsp=%u ret=%d res=%llu rsp0=%x\n",
			       wl ? "wl" : "legacy", c->app_id,
			       req.cmd_req_len, req.resp_len, ret, res[0],
			       req.resp_len >= 4 ?
			       *(u32 *)((u8 *)c->bounce + rsp_off) : 0);
		}
		/*
		 * TZ may write back into the request buffer (in-place blob
		 * updates); on stock the request lives in the user-visible
		 * shared buffer, so mirror that by copying it back.
		 */
		if (copy_to_user((void __user *)req_uva,
				 (u8 *)c->bounce + req_off, req.cmd_req_len))
			return -EFAULT;
		if (copy_to_user((void __user *)rsp_uva,
				 (u8 *)c->bounce + rsp_off, req.resp_len))
			return -EFAULT;
		if (!ret && res[0] == QSEOS_RESULT_SUCCESS)
			return 0;

		if ((!ret && res[0] == QSEOS_RESULT_INCOMPLETE) ||
		    (!ret && res[0] == QSEOS_RESULT_BLOCKED_ON_LISTENER)) {
			ret = qs_complete_listeners(c, res);
			if (ret)
				return ret;
			if (copy_to_user((void __user *)rsp_uva,
					 (u8 *)c->bounce + rsp_off,
					 req.resp_len))
				return -EFAULT;
			if (res[0] == QSEOS_RESULT_SUCCESS)
				return 0;
			pr_err("qseecom: SEND_CMD app %u failed after listeners (res=%llu)\n",
			       c->app_id, res[0]);
			return -EIO;
		}

		/*
		 * TZ rejected the command form.  Whether a given QSEE build
		 * expects the whitelist or the legacy SEND_DATA command is a
		 * property of the TZ firmware, so probe the other form once
		 * and remember which one the TEE accepts.
		 */
		pr_warn("qseecom: SEND_CMD %s rejected (smc=%ld res=%llu), trying %s\n",
			wl ? "whitelist" : "legacy", ret, res[0],
			wl ? "legacy" : "whitelist");
		if (wl || c->sg_tbl) {
			struct dagu_dump_rec *dr;

			memset((u8 *)c->bounce + rsp_off, 0, req.resp_len);
			dr = qs_dump_prep(c, req_off, rsp_off,
					  req.cmd_req_len, req.resp_len,
					  req_phys, rsp_phys, !wl);
			ret = qs_send_cmd_scm(c, !wl, req_phys,
					      req.cmd_req_len, rsp_phys,
					      req.resp_len, res2);
			dma_rmb();
			qs_dump_finish(dr, ret, res2,
				       (u8 *)c->bounce + rsp_off, req.resp_len,
				       (u8 *)c->bounce + req_off,
				       req.cmd_req_len);
			if (copy_to_user((void __user *)rsp_uva,
					 (u8 *)c->bounce + rsp_off,
					 req.resp_len))
				return -EFAULT;
			if (!ret && res2[0] == QSEOS_RESULT_SUCCESS) {
				qs_whitelist_supported = !wl;
				pr_err("qseecom: SEND_CMD switched to %s command\n",
					wl ? "legacy" : "whitelist");
				return 0;
			}
			pr_err("qseecom: SEND_CMD %s also failed (smc=%ld res=%llu/%llx/%llx)\n",
			       wl ? "legacy" : "whitelist", ret, res2[0],
			       res2[1], res2[2]);
		}
		return -EIO;
	}
	case QSEECOM_IOCTL_PERF_ENABLE_REQ:
	case QSEECOM_IOCTL_PERF_DISABLE_REQ:
	case QSEECOM_IOCTL_SET_BUS_SCALING_REQ:
	case QSEECOM_IOCTL_REGISTER_LISTENER_REQ: {
		struct qseecom_register_listener_req rl;
		struct dma_buf *dmabuf;
		struct dagu_ion_info info;
		struct qs_listener *l;
		u64 res[3] = {};
		u64 args[3];
		int r;

		if (copy_from_user(&rl, argp, sizeof(rl)))
			return -EFAULT;
		if (rl.ifd_data_fd < 0 || !rl.virt_sb_base || !rl.sb_size)
			return -EINVAL;
		mutex_lock(&qs_listener_lock);
		if (qs_find_listener(rl.listener_id)) {
			mutex_unlock(&qs_listener_lock);
			pr_err("qseecom: listener %u already registered\n",
			       rl.listener_id);
			return -EBUSY;
		}
		mutex_unlock(&qs_listener_lock);
		dmabuf = dma_buf_get(rl.ifd_data_fd);
		if (IS_ERR(dmabuf))
			return PTR_ERR(dmabuf);
		if (dagu_ion_get_info(dmabuf, &info)) {
			dma_buf_put(dmabuf);
			pr_err("qseecom: listener sb fd %d not a dagu ion buffer\n",
			       rl.ifd_data_fd);
			return -EINVAL;
		}
		l = kzalloc(sizeof(*l), GFP_KERNEL);
		if (!l) {
			dma_buf_put(dmabuf);
			return -ENOMEM;
		}
		l->id = rl.listener_id;
		l->sb = dmabuf;
		l->sb_phys = info.phys;
		l->sb_vaddr = info.vaddr;
		l->sb_size = rl.sb_size;
		l->user_sb_uva = (u64)(uintptr_t)rl.virt_sb_base;
		init_waitqueue_head(&l->rcv_wq);
		l->sg_tbl = qcom_tzmem_alloc(qs_pool, SGLISTINFO_TABLE_SIZE,
					     GFP_KERNEL);
		if (l->sg_tbl) {
			memset(l->sg_tbl, 0, SGLISTINFO_TABLE_SIZE);
			l->sg_tbl_phys = qcom_tzmem_to_phys(l->sg_tbl);
		}

		args[0] = rl.listener_id;
		args[1] = info.phys;
		args[2] = rl.sb_size;
		/* smcinvoke variant first (like downstream qsee_version >= 4.0) */
		r = qs_scm(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x06,
			   DAGU_SCM_ARGS(3, DAGU_SCM_VAL, DAGU_SCM_RW,
					 DAGU_SCM_VAL),
			   args, 3, res);
		if (r)
			r = qs_scm(TZ_OWNER_QSEE_OS, TZ_SVC_LISTENER, 0x01,
				   DAGU_SCM_ARGS(3, DAGU_SCM_VAL, DAGU_SCM_RW,
						 DAGU_SCM_VAL),
				   args, 3, res);
		if (r || res[0]) {
			pr_err("qseecom: register listener %u failed smc=%d res=%llu\n",
			       rl.listener_id, r, res[0]);
			if (l->sg_tbl)
				qcom_tzmem_free(l->sg_tbl);
			dma_buf_put(l->sb);
			kfree(l);
			return r ? r : -EPERM;
		}
		mutex_lock(&qs_listener_lock);
		list_add_tail(&l->list, &qs_listeners);
		mutex_unlock(&qs_listener_lock);
		c->listener_id = rl.listener_id;
		pr_err("qseecom: REGISTER_LISTENER id=%u sb=%pa+%u\n",
		       rl.listener_id, &l->sb_phys, rl.sb_size);
		return 0;
	}
	case QSEECOM_IOCTL_UNREGISTER_LISTENER_REQ: {
		mutex_lock(&qs_listener_lock);
		qs_listener_destroy_locked(c);
		mutex_unlock(&qs_listener_lock);
		return 0;
	}
	case 0x9705: {	/* QSEECOM_IOCTL_RECEIVE_REQ */
		struct qs_listener *l;
		int r;

		if (!c->listener_id)
			return -ENODATA;
		mutex_lock(&qs_listener_lock);
		l = qs_find_listener(c->listener_id);
		mutex_unlock(&qs_listener_lock);
		if (!l)
			return -ENODATA;
		r = wait_event_interruptible(l->rcv_wq,
					     l->rcv_req_flag || l->abort);
		if (r)
			return -ERESTARTSYS;
		if (l->abort)
			return -ENODEV;
		l->rcv_req_flag = 0;
		pr_err("qseecom: RECEIVE_REQ listener %u handing request to user\n",
		       c->listener_id);
		return 0;
	}
	case 0x9706: {	/* QSEECOM_IOCTL_SEND_RESP_REQ */
		struct qs_listener *l;

		if (!c->listener_id)
			return -EINVAL;
		mutex_lock(&qs_listener_lock);
		l = qs_find_listener(c->listener_id);
		mutex_unlock(&qs_listener_lock);
		if (!l)
			return -EINVAL;
		l->send_resp_flag = 1;
		wake_up_interruptible(&qs_send_resp_wq);
		pr_err("qseecom: SEND_RESP listener %u\n", c->listener_id);
		return 0;
	}
	case 0xc0409704: /* SEND_MODFD_CMD_REQ */
	case 0xc0409723: /* SEND_MODFD_CMD_64_REQ */
	case 0xc0309715: /* SEND_MODFD_RESP */
	case 0xc0309724: /* SEND_MODFD_RESP_64 */
		pr_warn("qseecom: modified cmd/resp ioctl 0x%x not implemented\n",
			cmd);
		return -EOPNOTSUPP;
	case QSEECOM_IOCTL_CREATE_KEY_REQ:
	case QSEECOM_IOCTL_WIPE_KEY_REQ:
		pr_warn("qseecom: key management ioctl 0x%x not implemented\n",
			cmd);
		return -EOPNOTSUPP;
	default:
		pr_warn("qseecom: unsupported ioctl 0x%x\n", cmd);
		return -ENOTTY;
	}
}

static int qs_open(struct inode *inode, struct file *filp)
{
	struct qs_client *c;

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	filp->private_data = c;
	return 0;
}

static int qs_release(struct inode *inode, struct file *filp)
{
	struct qs_client *c = filp->private_data;

	if (!c)
		return 0;
	c->abort = true;
	if (c->listener_id) {
		mutex_lock(&qs_listener_lock);
		qs_listener_destroy_locked(c);
		mutex_unlock(&qs_listener_lock);
	}
	if (c->sg_tbl)
		qcom_tzmem_free(c->sg_tbl);
	if (c->bounce)
		qcom_tzmem_free(c->bounce);
	if (c->sb)
		dma_buf_put(c->sb);
	kfree(c);
	return 0;
}

static const struct file_operations qs_fops = {
	.owner = THIS_MODULE,
	.open = qs_open,
	.release = qs_release,
	.unlocked_ioctl = qs_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = qs_ioctl,
#endif
};

static struct miscdevice qs_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "qseecom",
	.fops = &qs_fops,
	.mode = 0666,
};

static int dagu_qseecom_probe(struct platform_device *pdev)
{
	struct qcom_tzmem_pool_config cfg = {
		.initial_size = 0,
		.policy = QCOM_TZMEM_POLICY_ON_DEMAND,
		.max_size = SZ_16M,
	};
	int ret;

	qs_dev = &pdev->dev;
	if (!qcom_scm_get_tzmem_pool())
		return -EPROBE_DEFER;

	qs_pool = devm_qcom_tzmem_pool_new(qs_dev, &cfg);
	if (IS_ERR(qs_pool))
		return PTR_ERR(qs_pool);

	if (!qs_query_feature(FEATURE_ID_WHITELIST, &qs_whitelist_version) &&
	    qs_whitelist_version >= MAKE_WHITELIST_VERSION(1, 0, 0))
		qs_whitelist_supported = true;
	dev_err(qs_dev, "whitelist SEND_DATA: supported=%d (feature 0x%x)\n",
		 qs_whitelist_supported, qs_whitelist_version);

	if (!qs_dump_rec)
		qs_dump_rec = kzalloc(DAGU_DUMP_STRIDE, GFP_KERNEL);
	if (!qs_dump_map) {
		phys_addr_t pa = DAGU_DUMP_BASE;

		if (pfn_is_map_memory(__phys_to_pfn(pa))) {
			qs_dump_map = __va(pa);
		} else {
			qs_dump_map = memremap(pa, DAGU_DUMP_SIZE,
					       MEMREMAP_WB);
			if (IS_ERR_OR_NULL(qs_dump_map)) {
				qs_dump_map = ioremap(pa, DAGU_DUMP_SIZE);
				if (IS_ERR_OR_NULL(qs_dump_map))
					qs_dump_map = NULL;
			}
		}
	}
	dev_err(qs_dev, "debug dump channel phys=%llx map=%px rec=%px\n",
		(unsigned long long)DAGU_DUMP_BASE, qs_dump_map, qs_dump_rec);
	if (qs_dump_map && qs_dump_rec) {
		/* boot marker so the host can tell "probe ran" from "no latch" */
		memset(qs_dump_rec, 0, sizeof(*qs_dump_rec));
		qs_dump_rec->cmd = 0x4d41524bu; /* "MARK" */
		qs_dump_rec->h_cfu = 0x11111111u;
		qs_dump_emit(qs_dump_rec);
	}

	ret = misc_register(&qs_misc);
	if (ret) {
		dev_err(qs_dev, "misc_register(/dev/qseecom) failed: %d\n", ret);
		return ret;
	}
	dev_err(qs_dev, "dagu legacy /dev/qseecom compatibility ready\n");
	return 0;
}

static void dagu_qseecom_remove(struct platform_device *pdev)
{
	misc_deregister(&qs_misc);
	qs_pool = NULL;
	qs_dev = NULL;
}

static struct platform_driver dagu_qseecom_driver = {
	.probe = dagu_qseecom_probe,
	.remove = dagu_qseecom_remove,
	.driver = {
		.name = "dagu-qseecom-compat",
	},
};

static int __init dagu_qseecom_init(void)
{
	int ret;

	ret = platform_driver_register(&dagu_qseecom_driver);
	if (ret)
		return ret;
	platform_device_register_simple("dagu-qseecom-compat", -1, NULL, 0);
	return 0;
}

static void __exit dagu_qseecom_exit(void)
{
	platform_driver_unregister(&dagu_qseecom_driver);
}

module_init(dagu_qseecom_init);
module_exit(dagu_qseecom_exit);

MODULE_DESCRIPTION("dagu legacy /dev/qseecom compat for Android vendor TEE");
MODULE_LICENSE("GPL");
