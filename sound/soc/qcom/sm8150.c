// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2022, The Linux Foundation. All rights reserved.
 */

#include <dt-bindings/sound/qcom,q6afe.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of_device.h>
#include <linux/soundwire/sdw.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/jack.h>
#include <uapi/linux/input-event-codes.h>
#include "qdsp6/q6afe.h"
#include "qdsp6/q6asm.h"
#include "common.h"

#define DRIVER_NAME		"sm8150"

#define SLIM_MAX_TX_PORTS 16
#define SLIM_MAX_RX_PORTS 13
#define WCD934X_DEFAULT_MCLK_RATE	9600000

struct sm8150_snd_data {
	struct snd_soc_jack jack;
	bool jack_setup;
	bool slim_port_setup;
	bool stream_prepared[AFE_PORT_MAX];
	struct snd_soc_card *card;
	uint32_t quat_tdm_clk_count;
	bool tdm_clock_suspended;
	bool tdm_clock_uncertain;
	struct sdw_stream_runtime *sruntime[AFE_PORT_MAX];
};

/*
 * Stock nabu normal speaker path: two-channel TDM on slots 4/5, with the
 * amplifier feedback on slots 0/1.  The four-channel path is only used for
 * 4-channel playback and is not the default stereo route.
 */
static const unsigned int tdm_rx_slot_offset[2] = {16, 20};
static const unsigned int tdm_tx_slot_offset[2] = {0, 4};

static const struct {
	unsigned int rx[2];
} cs35l41_tdm_channel_map[] = {
	/*
	 * The Android stereo stream reaches the AFE on slots 4 (left) and 5
	 * (right) only.  Feed both the left-side and right-side amplifiers
	 * from those two active slots so all four speakers play; ASPRX2 keeps
	 * the stock feedback reference slots.
	 */
	{.rx = {5, 1}}, /* BR: right, ASPRX2 slot 1 */
	{.rx = {5, 0}}, /* TR: right, ASPRX2 slot 0 */
	{.rx = {4, 3}}, /* BL: left,  ASPRX2 slot 3 */
	{.rx = {4, 2}}, /* TL: left,  ASPRX2 slot 2 */
};

static int sm8150_be_hw_params_fixup(struct snd_soc_pcm_runtime *rtd,
				     struct snd_pcm_hw_params *params)
{
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_interval *rate = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval *channels = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_CHANNELS);
	struct snd_mask *fmt = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);

	rate->min = rate->max = 48000;
	if (cpu_dai->id == QUATERNARY_TDM_RX_0)
		channels->min = channels->max = 2;
	else
		channels->min = channels->max = 2;
	snd_mask_none(fmt);

	switch (cpu_dai->id) {
	case SLIMBUS_0_RX...SLIMBUS_6_TX:
		snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S16_LE);
		break;
	default:
		snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S24_LE);
		break;
	}

	return 0;
}

static int sm8150_slim_snd_hw_params(struct snd_pcm_substream *substream,
				     struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai;
	struct sm8150_snd_data *pdata = snd_soc_card_get_drvdata(rtd->card);
	u32 rx_ch[SLIM_MAX_RX_PORTS], tx_ch[SLIM_MAX_TX_PORTS];
	struct sdw_stream_runtime *sruntime;
	u32 rx_ch_cnt = 0, tx_ch_cnt = 0;
	int ret = 0, i;

	for_each_rtd_codec_dais(rtd, i, codec_dai) {
		sruntime = snd_soc_dai_get_stream(codec_dai,
						  substream->stream);
		if (sruntime != ERR_PTR(-ENOTSUPP))
			pdata->sruntime[cpu_dai->id] = sruntime;

		ret = snd_soc_dai_get_channel_map(codec_dai,
				&tx_ch_cnt, tx_ch, &rx_ch_cnt, rx_ch);

		if (ret != 0 && ret != -ENOTSUPP) {
			pr_err("failed to get codec chan map, err:%d\n", ret);
			return ret;
		} else if (ret == -ENOTSUPP) {
			/* Ignore unsupported */
			continue;
		}

		if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
			ret = snd_soc_dai_set_channel_map(cpu_dai, 0, NULL,
							  rx_ch_cnt, rx_ch);
		else
			ret = snd_soc_dai_set_channel_map(cpu_dai, tx_ch_cnt,
							  tx_ch, 0, NULL);
	}

	return 0;
}

static int sm8150_tdm_snd_hw_params(struct snd_pcm_substream *substream,
					struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai;
	int ret = 0, j;
	int channels, slot_width;

	switch (params_format(params)) {
	case SNDRV_PCM_FORMAT_S24_LE:
		slot_width = 32;
		break;
	default:
		dev_err(rtd->dev, "%s: invalid param format 0x%x\n",
				__func__, params_format(params));
		return -EINVAL;
	}

	channels = params_channels(params);
	if (channels != 2) {
		dev_err(rtd->dev, "%s: expected 2 TDM channels, got %d\n",
				__func__, channels);
		return -EINVAL;
	}

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		ret = snd_soc_dai_set_tdm_slot(cpu_dai, 0, 0x30,
				8, slot_width);
		if (ret < 0) {
			dev_err(rtd->dev, "%s: failed to set tdm slot, err:%d\n",
					__func__, ret);
			goto end;
		}

		ret = snd_soc_dai_set_channel_map(cpu_dai, 0, NULL,
				channels, tdm_rx_slot_offset);
		if (ret < 0) {
			dev_err(rtd->dev, "%s: failed to set channel map, err:%d\n",
					__func__, ret);
			goto end;
		}
	} else {
		ret = snd_soc_dai_set_tdm_slot(cpu_dai, 0x03, 0,
				8, slot_width);
		if (ret < 0) {
			dev_err(rtd->dev, "%s: failed to set tdm slot, err:%d\n",
					__func__, ret);
			goto end;
		}

		ret = snd_soc_dai_set_channel_map(cpu_dai,
				channels, tdm_tx_slot_offset,
				0, NULL);
		if (ret < 0) {
			dev_err(rtd->dev, "%s: failed to set channel map, err:%d\n",
					__func__, ret);
			goto end;
		}
	}

	for_each_rtd_codec_dais(rtd, j, codec_dai) {
		/* call dai driver's set_sysclk() callback */
		ret = snd_soc_dai_set_sysclk(codec_dai, 0,
					     12288000, SND_SOC_CLOCK_IN);
		if (ret < 0) {
			dev_err(codec_dai->dev, "fail to set sysclk, ret %d\n",
				ret);
			return ret;
		}

		/* call component driver's set_sysclk() callback */
		ret = snd_soc_component_set_sysclk(codec_dai->component,
						   0, 0,
						   12288000, SND_SOC_CLOCK_IN);
		if (ret < 0) {
			dev_err(codec_dai->dev, "fail to set component sysclk, ret %d\n",
				ret);
			return ret;
		}

		/* setup the two ASP RX slots of this amplifier */
		ret = snd_soc_dai_set_channel_map(codec_dai, 0, NULL,
						  ARRAY_SIZE(cs35l41_tdm_channel_map[j].rx),
						  (unsigned int *)cs35l41_tdm_channel_map[j].rx);
		if (ret < 0) {
			dev_err(codec_dai->dev, "fail to set channel map, ret %d\n",
				ret);
			return ret;
		}
	}

end:
	return ret;
}

static int sm8150_snd_hw_params(struct snd_pcm_substream *substream,
					struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	int ret = 0;

	switch (cpu_dai->id) {
	case QUATERNARY_TDM_RX_0:
	case QUATERNARY_TDM_TX_0:
		ret = sm8150_tdm_snd_hw_params(substream, params);
		break;
	case SLIMBUS_0_RX...SLIMBUS_6_TX:
		ret = sm8150_slim_snd_hw_params(substream, params);
		break;
	default:
		pr_err("%s: invalid dai id 0x%x\n", __func__, cpu_dai->id);
		break;
	}
	return ret;
}

static int sm8150_dai_init(struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_card *card = rtd->card;
	struct snd_soc_dai *codec_dai = snd_soc_rtd_to_codec(rtd, 0);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct sm8150_snd_data *pdata = snd_soc_card_get_drvdata(card);
	struct snd_soc_dai_link *link = rtd->dai_link;
	struct snd_jack *jack;
	/*
	 * Codec SLIMBUS configuration
	 * RX1, RX2, RX3, RX4, RX5, RX6, RX7, RX8, RX9, RX10, RX11, RX12, RX13
	 * TX1, TX2, TX3, TX4, TX5, TX6, TX7, TX8, TX9, TX10, TX11, TX12, TX13
	 * TX14, TX15, TX16
	 */
	unsigned int rx_ch[SLIM_MAX_RX_PORTS] = {144, 145, 146, 147, 148, 149,
					150, 151, 152, 153, 154, 155, 156};
	unsigned int tx_ch[SLIM_MAX_TX_PORTS] = {128, 129, 130, 131, 132, 133,
					    134, 135, 136, 137, 138, 139,
					    140, 141, 142, 143};
	int rval, i;


	if (!pdata->jack_setup) {
		rval = snd_soc_card_jack_new(card, "Headset Jack",
				SND_JACK_HEADSET |
				SND_JACK_HEADPHONE |
				SND_JACK_BTN_0 | SND_JACK_BTN_1 |
				SND_JACK_BTN_2 | SND_JACK_BTN_3,
				&pdata->jack);

		if (rval < 0) {
			dev_err(card->dev, "Unable to add Headphone Jack\n");
			return rval;
		}

		jack = pdata->jack.jack;

		snd_jack_set_key(jack, SND_JACK_BTN_0, KEY_PLAYPAUSE);
		snd_jack_set_key(jack, SND_JACK_BTN_1, KEY_VOICECOMMAND);
		snd_jack_set_key(jack, SND_JACK_BTN_2, KEY_VOLUMEUP);
		snd_jack_set_key(jack, SND_JACK_BTN_3, KEY_VOLUMEDOWN);
		pdata->jack_setup = true;
	}

	switch (cpu_dai->id) {
	case SLIMBUS_0_RX...SLIMBUS_6_TX:
		/* setting up wcd multiple times for slim port is redundant */
		if (pdata->slim_port_setup || !link->no_pcm)
			return 0;

		for_each_rtd_codec_dais(rtd, i, codec_dai) {
			rval = snd_soc_dai_set_channel_map(codec_dai,
							  ARRAY_SIZE(tx_ch),
							  tx_ch,
							  ARRAY_SIZE(rx_ch),
							  rx_ch);
			if (rval != 0 && rval != -ENOTSUPP)
				return rval;

			snd_soc_dai_set_sysclk(codec_dai, 0,
					       WCD934X_DEFAULT_MCLK_RATE,
					       SNDRV_PCM_STREAM_PLAYBACK);

			rval = snd_soc_component_set_jack(codec_dai->component,
							  &pdata->jack, NULL);
			if (rval != 0 && rval != -ENOTSUPP) {
				dev_warn(card->dev, "Failed to set jack: %d\n", rval);
				return rval;
			}
		}

		pdata->slim_port_setup = true;

		break;
	default:
		break;
	}

	return 0;
}

static int sm8150_tdm_clock(struct snd_soc_dai *dai, bool enable)
{
	struct sm8150_snd_data *data = snd_soc_card_get_drvdata(dai->component->card);
	int ret;

	ret = snd_soc_dai_set_sysclk(dai, Q6AFE_LPASS_CLK_ID_QUAD_TDM_IBIT,
				     enable ? 12288000 : 0, SNDRV_PCM_STREAM_PLAYBACK);
	if (!ret || ret == -EALREADY) {
		data->tdm_clock_uncertain = false;
		return 0;
	}
	if (!enable || ret == -ETIMEDOUT)
		data->tdm_clock_uncertain = true;
	return ret;
}

static int sm8150_snd_startup(struct snd_pcm_substream *substream)
{
	unsigned int fmt = SND_SOC_DAIFMT_CBC_CFC;
	unsigned int codec_dai_fmt = SND_SOC_DAIFMT_CBC_CFC;
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_card *card = rtd->card;
	struct sm8150_snd_data *data = snd_soc_card_get_drvdata(card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai;
	int i, ret;

	switch (cpu_dai->id) {
	case QUATERNARY_TDM_RX_0:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_DSP_A;
		if (!data->quat_tdm_clk_count) {
			ret = sm8150_tdm_clock(cpu_dai, true);
			if (ret)
				return ret;
			data->tdm_clock_suspended = false;
		}
		data->quat_tdm_clk_count++;
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		for_each_rtd_codec_dais(rtd, i, codec_dai)
			snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case SLIMBUS_0_RX...SLIMBUS_6_TX:
		break;
	default:
		pr_err("%s: invalid dai id 0x%x\n", __func__, cpu_dai->id);
		break;
	}
	return 0;
}

static void sm8150_snd_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_card *card = rtd->card;
	struct sm8150_snd_data *data = snd_soc_card_get_drvdata(card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	switch (cpu_dai->id) {
	case QUATERNARY_TDM_RX_0:
		if (data->quat_tdm_clk_count && !--data->quat_tdm_clk_count) {
			if (!data->tdm_clock_suspended || data->tdm_clock_uncertain)
				sm8150_tdm_clock(cpu_dai, false);
			data->tdm_clock_suspended = false;
		}
		break;
	case QUATERNARY_TDM_TX_0:
	case SLIMBUS_0_RX...SLIMBUS_6_TX:
	case QUATERNARY_MI2S_RX:
		break;
	default:
		pr_err("%s: invalid dai id 0x%x\n", __func__, cpu_dai->id);
		break;
	}
}

static int sm8150_snd_prepare(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sm8150_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct sdw_stream_runtime *sruntime = data->sruntime[cpu_dai->id];
	int ret;

	if (cpu_dai->id == QUATERNARY_TDM_RX_0 && data->tdm_clock_suspended) {
		ret = sm8150_tdm_clock(cpu_dai, true);
		if (ret)
			return ret;
		data->tdm_clock_suspended = false;
	}

	if (!sruntime)
		return 0;

	if (data->stream_prepared[cpu_dai->id]) {
		sdw_disable_stream(sruntime);
		sdw_deprepare_stream(sruntime);
		data->stream_prepared[cpu_dai->id] = false;
	}

	ret = sdw_prepare_stream(sruntime);
	if (ret)
		return ret;

	/**
	 * NOTE: there is a strict hw requirement about the ordering of port
	 * enables and actual WSA881x PA enable. PA enable should only happen
	 * after soundwire ports are enabled if not DC on the line is
	 * accumulated resulting in Click/Pop Noise
	 * PA enable/mute are handled as part of codec DAPM and digital mute.
	 */

	ret = sdw_enable_stream(sruntime);
	if (ret) {
		sdw_deprepare_stream(sruntime);
		return ret;
	}
	data->stream_prepared[cpu_dai->id] = true;

	return ret;
}

static int sm8150_snd_hw_free(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sm8150_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct sdw_stream_runtime *sruntime = data->sruntime[cpu_dai->id];

	if (sruntime && data->stream_prepared[cpu_dai->id]) {
		sdw_disable_stream(sruntime);
		sdw_deprepare_stream(sruntime);
		data->stream_prepared[cpu_dai->id] = false;
	}

	return 0;
}

static const struct snd_soc_ops sm8150_be_ops = {
	.hw_params = sm8150_snd_hw_params,
	.hw_free = sm8150_snd_hw_free,
	.prepare = sm8150_snd_prepare,
	.startup = sm8150_snd_startup,
	.shutdown = sm8150_snd_shutdown,
};

static void sm8150_add_be_ops(struct snd_soc_card *card)
{
	struct snd_soc_dai_link *link;
	int i;

	for_each_card_prelinks(card, i, link) {
		/* Nabu's dummy frontend codec requests delayed DAPM shutdown.
		 * That keeps the amps on until after the backend stops its clocks,
		 * so CS35L41 cannot signal PDN_DONE. Stop the frontend immediately
		 * in hw_free while the backend clocks are still running.
		 */
		if (of_machine_is_compatible("xiaomi,nabu") && link->dynamic) {
			link->ignore_pmdown_time = 1;
			/* Suspend the user PCM once. DPCM triggers its backends. */
			link->ignore_suspend = 0;
		}
		if (link->no_pcm == 1) {
			link->be_hw_params_fixup = sm8150_be_hw_params_fixup;
			link->ops = &sm8150_be_ops;
		}
		link->init = sm8150_dai_init;
	}
}

static const struct snd_soc_dapm_widget nabu_speaker_widgets[] = {
	SND_SOC_DAPM_SPK("BR Speaker", NULL),
	SND_SOC_DAPM_SPK("TR Speaker", NULL),
	SND_SOC_DAPM_SPK("BL Speaker", NULL),
	SND_SOC_DAPM_SPK("TL Speaker", NULL),
};

static int sm8150_fix_nabu_speaker_routes(struct snd_soc_card *card)
{
	static const char * const outputs[] = {
		"BR SPK", "TR SPK", "BL SPK", "TL SPK",
	};
	struct snd_soc_dapm_route *routes;
	unsigned int found = 0, j;
	int i;

	if (!of_machine_is_compatible("xiaomi,nabu"))
		return 0;

	/* The legacy Nabu DT feeds the speaker outputs back into the PCM
	 * frontend, creating a DAPM cycle that stays powered after STOP.
	 * Repair only that exact four-speaker layout. A corrected DT needs
	 * no workaround, and unrelated routes must retain their meaning.
	 */
	for (i = 0; i < card->num_of_dapm_routes; i++) {
		const struct snd_soc_dapm_route *r = &card->of_dapm_routes[i];

		if (r->control || strcmp(r->sink, "MultiMedia1 Playback"))
			continue;
		for (j = 0; j < ARRAY_SIZE(outputs); j++)
			if (!strcmp(r->source, outputs[j]))
				found |= BIT(j);
	}
	if (found != GENMASK(3, 0))
		return 0;

	routes = devm_kmemdup(card->dev, card->of_dapm_routes,
			      sizeof(*routes) * card->num_of_dapm_routes,
			      GFP_KERNEL);
	if (!routes)
		return -ENOMEM;

	for (i = 0; i < card->num_of_dapm_routes; i++) {
		if (routes[i].control || strcmp(routes[i].sink, "MultiMedia1 Playback"))
			continue;
		for (j = 0; j < ARRAY_SIZE(outputs); j++)
			if (!strcmp(routes[i].source, outputs[j]))
				routes[i].sink = nabu_speaker_widgets[j].name;
	}
	card->of_dapm_routes = routes;
	card->dapm_widgets = nabu_speaker_widgets;
	card->num_dapm_widgets = ARRAY_SIZE(nabu_speaker_widgets);
	dev_info(card->dev, "corrected Nabu speaker routes to physical endpoints\n");

	return 0;
}

static int sm8150_platform_probe(struct platform_device *pdev)
{
	struct snd_soc_card *card;
	struct sm8150_snd_data *data;
	struct device *dev = &pdev->dev;
	int ret;

	card = devm_kzalloc(dev, sizeof(*card), GFP_KERNEL);
	if (!card)
		return -ENOMEM;

	/* Allocate the private data */
	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	card->driver_name = DRIVER_NAME;
	card->dev = dev;
	card->owner = THIS_MODULE;
	dev_set_drvdata(dev, card);
	ret = qcom_snd_parse_of(card);
	if (ret)
		return ret;
	ret = sm8150_fix_nabu_speaker_routes(card);
	if (ret)
		return ret;

	data->card = card;
	snd_soc_card_set_drvdata(card, data);

	sm8150_add_be_ops(card);
	return devm_snd_soc_register_card(dev, card);
}

static const struct of_device_id snd_sm8150_dt_match[] = {
	{.compatible = "qcom,sm8150-sndcard"},
	{}
};

MODULE_DEVICE_TABLE(of, snd_sm8150_dt_match);

/* If a backend cannot be restored, don't let ALSA resume an apparently
 * live frontend with no hardware behind it. Re-prepare will retry the
 * clock, port and stream setup through their normal paths.
 */
static void sm8150_pm_port_failed(struct snd_soc_pcm_runtime *be)
{
	struct snd_soc_dpcm *dpcm;
	int stream;

	for_each_pcm_streams(stream) {
		if (list_empty(&be->dpcm[stream].fe_clients))
			continue;
		/* Keep this path off when DAPM resumes, especially when the
		 * speaker bit clock could not be restored. Prepare reopens it.
		 */
		snd_soc_dapm_stream_stop(be, stream);
		if (be->dpcm[stream].state == SND_SOC_DPCM_STATE_PREPARE)
			be->dpcm[stream].state = SND_SOC_DPCM_STATE_STOP;
		for_each_dpcm_fe(be, stream, dpcm) {
			struct snd_soc_dpcm_runtime *fe = &dpcm->fe->dpcm[stream];
			struct snd_pcm_substream *s;

			s = snd_soc_dpcm_get_substream(dpcm->fe, stream);
			if (!s || !s->runtime)
				continue;
			snd_soc_dapm_stream_stop(dpcm->fe, stream);
			guard(pcm_stream_lock_irqsave)(s);
			/* No peer can resume this BE without a new prepare. */
			if (fe->state == SND_SOC_DPCM_STATE_PAUSED ||
			    fe->state == SND_SOC_DPCM_STATE_SUSPEND ||
			    fe->state == SND_SOC_DPCM_STATE_PREPARE)
				fe->state = SND_SOC_DPCM_STATE_STOP;
			if (s->runtime->state == SNDRV_PCM_STATE_SUSPENDED)
				snd_pcm_stop(s, SNDRV_PCM_STATE_XRUN);
		}
	}
}

static bool sm8150_be_running(struct snd_soc_pcm_runtime *be)
{
	int stream;

	for_each_pcm_streams(stream) {
		struct snd_pcm_substream *s = snd_soc_dpcm_get_substream(be, stream);

		if (!s)
			continue;
		guard(pcm_stream_lock_irqsave)(s);
		if (be->dpcm[stream].be_start || be->dpcm[stream].be_stop_pending)
			return true;
	}
	return false;
}

static int sm8150_pm_ports(struct snd_soc_card *card, bool sleep)
{
	struct sm8150_snd_data *data = snd_soc_card_get_drvdata(card);
	struct snd_soc_pcm_runtime *rtd;
	int ret = 0;

	snd_soc_dpcm_mutex_lock(card);
	for_each_card_rtds(card, rtd) {
		struct snd_soc_dai *dai;
		bool tdm;

		if (!rtd->dai_link->no_pcm)
			continue;
		dai = snd_soc_rtd_to_cpu(rtd, 0);
		if (sleep && sm8150_be_running(rtd)) {
			ret = -EBUSY;
			goto failed;
		}
		tdm = dai->id == QUATERNARY_TDM_RX_0 && data->quat_tdm_clk_count;
		if (!sleep && tdm && data->tdm_clock_suspended) {
			ret = sm8150_tdm_clock(dai, true);
			if (ret)
				goto failed;
			data->tdm_clock_suspended = false;
		}

		ret = q6afe_dai_set_sleep(dai, sleep);
		if (ret)
			goto failed;
		if (sleep && dai->id == QUATERNARY_TDM_RX_0 &&
		    ((tdm && !data->tdm_clock_suspended) || data->tdm_clock_uncertain)) {
			/* Retry a failed shutdown even with no remaining users.
			 * Only a clock still in use needs restoration on abort.
			 */
			data->tdm_clock_suspended = tdm;
			ret = sm8150_tdm_clock(dai, false);
			if (ret)
				goto failed;
		}
		continue;
failed:
		dev_err(card->dev, "Cannot %s %s: %d\n", sleep ? "suspend" : "restore",
			rtd->dai_link->name, ret);
		if (sleep)
			break;
		sm8150_pm_port_failed(rtd);
	}
	snd_soc_dpcm_mutex_unlock(card);
	return ret;
}

/* The card, SLIMbus controller and amplifier I2C devices are siblings in
 * the PM graph. Quiesce the frontends and power down DAPM while all buses
 * still work. Restore the card after the controllers and amplifiers, also
 * when another device aborts the sleep transition.
 */
static int sm8150_pm_prepare(struct device *dev)
{
	struct snd_soc_card *card = dev_get_drvdata(dev);
	struct snd_soc_pcm_runtime *rtd;
	struct snd_pcm_substream *s;
	int stream, ret;

	if (!of_machine_is_compatible("xiaomi,nabu"))
		return 0;

	ret = snd_soc_suspend(dev);
	if (ret || !snd_soc_card_is_instantiated(card))
		return ret;

	/* ALSA skips already paused streams and ignores sync_stop errors.
	 * Verify every Nabu frontend before letting sibling buses suspend.
	 * A confirmed Q6ASM pause has no further work here.
	 */
	for_each_card_rtds(card, rtd) {
		struct snd_soc_dai *dai;

		if (!rtd->dai_link->dynamic || !rtd->pcm)
			continue;
		guard(mutex)(&rtd->pcm->open_mutex);
		dai = snd_soc_rtd_to_cpu(rtd, 0);
		ret = q6asm_quiesce_retired_pcm(dai->dev, dai->driver->id);
		if (ret)
			goto abort;
		for_each_pcm_streams(stream) {
			s = rtd->pcm->streams[stream].substream;
			if (!s || !s->runtime || !s->ops || !s->ops->sync_stop)
				continue;
			scoped_guard(pcm_stream_lock_irqsave, s) {
				if (snd_pcm_running(s)) {
					ret = -EBUSY;
					goto abort;
				}
			}
			ret = s->ops->sync_stop(s);
			if (ret < 0)
				goto abort;
		}
	}
	/* Keep the amplifier clocks until DAPM has powered down the path. */
	ret = sm8150_pm_ports(card, true);
	if (!ret)
		return 0;
	sm8150_pm_ports(card, false);

abort:
	/* A device which fails prepare does not receive complete. */
	snd_soc_resume(dev);
	return ret == -EAGAIN ? -EBUSY : ret;
}

static void sm8150_pm_complete(struct device *dev)
{
	struct snd_soc_card *card = dev_get_drvdata(dev);

	if (!of_machine_is_compatible("xiaomi,nabu") || !snd_soc_card_is_instantiated(card))
		return;
	sm8150_pm_ports(card, false);
	snd_soc_resume(dev);
}

static const struct dev_pm_ops sm8150_pm_ops = {
	.prepare = sm8150_pm_prepare,
	.complete = sm8150_pm_complete,
};

static struct platform_driver snd_sm8150_driver = {
	.probe  = sm8150_platform_probe,
	.driver = {
		.name = "snd-sm8150",
		.pm = pm_sleep_ptr(&sm8150_pm_ops),
		.of_match_table = snd_sm8150_dt_match,
	},
};
module_platform_driver(snd_sm8150_driver);
MODULE_AUTHOR("map220v <map220v300@gmail.com");
MODULE_DESCRIPTION("SM8150 ASoC Machine Driver");
MODULE_LICENSE("GPL v2");
