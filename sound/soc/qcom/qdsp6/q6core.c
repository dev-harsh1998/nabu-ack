// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2011-2017, The Linux Foundation. All rights reserved.
// Copyright (c) 2018, Linaro Limited

#include <linux/slab.h>
#include <linux/completion.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/jiffies.h>
#include <linux/soc/qcom/apr.h>
#include "q6core.h"
#include "q6dsp-errno.h"

#define ADSP_STATE_READY_TIMEOUT_MS    3000
#define Q6_READY_TIMEOUT_MS 100
#define AVCS_CMD_ADSP_EVENT_GET_STATE		0x0001290C
#define AVCS_CMDRSP_ADSP_EVENT_GET_STATE	0x0001290D
#define AVCS_GET_VERSIONS       0x00012905
#define AVCS_GET_VERSIONS_RSP   0x00012906
#define AVCS_CMD_GET_FWK_VERSION	0x001292c
#define AVCS_CMDRSP_GET_FWK_VERSION	0x001292d

struct avcs_svc_info {
	uint32_t service_id;
	uint32_t version;
} __packed;

struct avcs_cmdrsp_get_version {
	uint32_t build_id;
	uint32_t num_services;
	struct avcs_svc_info svc_api_info[];
} __packed;

/* for ADSP2.8 and above */
struct avcs_svc_api_info {
	uint32_t service_id;
	uint32_t api_version;
	uint32_t api_branch_version;
} __packed;

struct avcs_cmdrsp_get_fwk_version {
	uint32_t build_major_version;
	uint32_t build_minor_version;
	uint32_t build_branch_version;
	uint32_t build_subbranch_version;
	uint32_t num_services;
	struct avcs_svc_api_info svc_api_info[];
} __packed;

struct q6core {
	struct apr_device *adev;
	struct completion done;
	spinlock_t response_lock; /* protects the current query against late APR replies */
	u32 token;
	u32 pending;
	int result;
	uint32_t avcs_state;
	struct avcs_cmdrsp_get_fwk_version *fwk_version;
	struct avcs_cmdrsp_get_version *svc_version;
};

static DEFINE_MUTEX(core_lock);
static struct q6core *g_core;
static u32 core_seq;

static int q6core_callback(struct apr_device *adev, struct apr_resp_pkt *data)
{
	struct q6core *core = dev_get_drvdata(&adev->dev);
	const struct aprv2_ibasic_rsp_result_t *result = data->payload;
	const struct apr_hdr *hdr = &data->hdr;
	size_t size = data->payload_size;
	int ret = 0;

	guard(spinlock_irqsave)(&core->response_lock);
	if (!core->pending || core->token != hdr->token)
		return 0;
	switch (hdr->opcode) {
	case APR_BASIC_RSP_RESULT:
		if (size < sizeof(*result) || result->opcode != core->pending || !result->status)
			return 0;
		ret = result->status == ADSP_EUNSUPPORTED ? -EOPNOTSUPP : -EIO;
		break;
	case AVCS_CMDRSP_GET_FWK_VERSION: {
		const struct avcs_cmdrsp_get_fwk_version *fwk = data->payload;

		if (core->pending != AVCS_CMD_GET_FWK_VERSION || size < sizeof(*fwk) ||
		    struct_size(fwk, svc_api_info, fwk->num_services) > size)
			return -EINVAL;
		core->fwk_version = kmemdup(fwk, size, GFP_ATOMIC);
		if (!core->fwk_version)
			ret = -ENOMEM;
		break;
	}
	case AVCS_GET_VERSIONS_RSP: {
		const struct avcs_cmdrsp_get_version *v = data->payload;

		if (core->pending != AVCS_GET_VERSIONS || size < sizeof(*v) ||
		    struct_size(v, svc_api_info, v->num_services) > size)
			return -EINVAL;
		core->svc_version = kmemdup(v, size, GFP_ATOMIC);
		if (!core->svc_version)
			ret = -ENOMEM;
		break;
	}
	case AVCS_CMDRSP_ADSP_EVENT_GET_STATE:
		if (core->pending != AVCS_CMD_ADSP_EVENT_GET_STATE || size < sizeof(u32))
			return -EINVAL;
		core->avcs_state = *(u32 *)data->payload;
		break;
	default:
		return 0;
	}

	core->result = ret;
	core->pending = 0;
	complete(&core->done);
	return 0;
}

static int q6core_query(struct q6core *core, u32 cmd)
{
	unsigned long timeout = msecs_to_jiffies(Q6_READY_TIMEOUT_MS);
	struct apr_pkt pkt = {};
	int rc;

	lockdep_assert_held(&core_lock);
	pkt.hdr.hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
				      APR_HDR_LEN(APR_HDR_SIZE), APR_PKT_VER);
	pkt.hdr.pkt_size = APR_HDR_SIZE;
	pkt.hdr.opcode = cmd;
	scoped_guard(spinlock_irqsave, &core->response_lock) {
		reinit_completion(&core->done);
		core->token = ++core_seq;
		pkt.hdr.token = core->token;
		core->pending = cmd;
	}

	rc = apr_send_pkt(core->adev, &pkt);
	if (rc >= 0 && !wait_for_completion_timeout(&core->done, timeout))
		rc = -ETIMEDOUT;

	guard(spinlock_irqsave)(&core->response_lock);
	if (!core->pending)
		return core->result;
	core->pending = 0;
	return rc;
}

/**
 * q6core_get_svc_api_info() - Get version number of a service.
 *
 * @svc_id: service id of the service.
 * @ainfo: Valid struct pointer to fill svc api information.
 *
 * Return: zero on success and error code on failure or unsupported
 */
int q6core_get_svc_api_info(int svc_id, struct q6core_svc_api_info *ainfo)
{
	int i;
	int ret = -EOPNOTSUPP;

	guard(mutex)(&core_lock);
	if (!g_core || !ainfo)
		return -ENODEV;

	if (!g_core->fwk_version && !g_core->svc_version) {
		ret = q6core_query(g_core, AVCS_CMD_GET_FWK_VERSION);
		if (ret == -EOPNOTSUPP)
			ret = q6core_query(g_core, AVCS_GET_VERSIONS);
		if (ret)
			return ret;
		ret = -EOPNOTSUPP;
	}

	if (g_core->fwk_version) {
		for (i = 0; i < g_core->fwk_version->num_services; i++) {
			struct avcs_svc_api_info *info;

			info = &g_core->fwk_version->svc_api_info[i];
			if (svc_id != info->service_id)
				continue;

			ainfo->api_version = info->api_version;
			ainfo->api_branch_version = info->api_branch_version;
			ret = 0;
			break;
		}
	} else if (g_core->svc_version) {
		for (i = 0; i < g_core->svc_version->num_services; i++) {
			struct avcs_svc_info *info;

			info = &g_core->svc_version->svc_api_info[i];
			if (svc_id != info->service_id)
				continue;

			ainfo->api_version = info->version;
			ainfo->api_branch_version = 0;
			ret = 0;
			break;
		}
	}

	return ret;
}
EXPORT_SYMBOL_GPL(q6core_get_svc_api_info);

/**
 * q6core_is_adsp_ready() - Get status of adsp
 *
 * Return: Will be an true if adsp is ready and false if not.
 */
bool q6core_is_adsp_ready(void)
{
	unsigned long timeout;
	int ret;

	guard(mutex)(&core_lock);
	if (!g_core)
		return false;

	timeout = jiffies + msecs_to_jiffies(ADSP_STATE_READY_TIMEOUT_MS);
	do {
		ret = q6core_query(g_core, AVCS_CMD_ADSP_EVENT_GET_STATE);
		if (ret == -EOPNOTSUPP || (!ret && g_core->avcs_state))
			return true;
		if (ret && ret != -ETIMEDOUT)
			return false;
	} while (time_before(jiffies, timeout));
	return false;
}
EXPORT_SYMBOL_GPL(q6core_is_adsp_ready);

static int q6core_probe(struct apr_device *adev)
{
	struct q6core *core;

	guard(mutex)(&core_lock);
	if (g_core)
		return -EBUSY;
	core = kzalloc(sizeof(*core), GFP_KERNEL);
	if (!core)
		return -ENOMEM;

	core->adev = adev;
	init_completion(&core->done);
	spin_lock_init(&core->response_lock);
	dev_set_drvdata(&adev->dev, core);
	g_core = core;
	return 0;
}

static void q6core_exit(struct apr_device *adev)
{
	struct q6core *core = dev_get_drvdata(&adev->dev);

	guard(mutex)(&core_lock);
	g_core = NULL;
	kfree(core->fwk_version);
	kfree(core->svc_version);
	kfree(core);
}

#ifdef CONFIG_OF
static const struct of_device_id q6core_device_id[]  = {
	{ .compatible = "qcom,q6core" },
	{},
};
MODULE_DEVICE_TABLE(of, q6core_device_id);
#endif

static struct apr_driver qcom_q6core_driver = {
	.probe = q6core_probe,
	.remove = q6core_exit,
	.callback = q6core_callback,
	.driver = {
		.name = "qcom-q6core",
		.of_match_table = of_match_ptr(q6core_device_id),
	},
};

module_apr_driver(qcom_q6core_driver);
MODULE_DESCRIPTION("q6 core");
MODULE_LICENSE("GPL v2");
