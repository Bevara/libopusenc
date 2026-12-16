/*
 *			GPAC - Multimedia Framework C SDK
 *
 *  This file is part of GPAC / libopus Opus encoder filter - talks
 *  directly to libopus's native API (opus_encoder_create/opus_encode/
 *  opus_encoder_destroy). Reuses the same libopus.a already built and
 *  used by filters/libopus's decoder (dec_opus.c). Used as a progressive/
 *  MSE-compatible audio path: Opus-in-mp4 is MSE-supported (unlike MP3,
 *  which Chrome's MSE only accepts as a bare "audio/mpeg" elementary
 *  stream, never inside an ISOBMFF/mp4 container), and this project has
 *  no working native AAC encoder.
 */

#include <gpac/filters.h>
#include <gpac/constants.h>
#include <gpac/mpeg4_odf.h>
#include <string.h>

#include <opus.h>
#include <opus_multistream.h>

/* Opus only supports these fixed sample rates */
#define OPUSENC_TARGET_RATE 48000
/* 20ms frame at 48kHz - a standard, widely-used Opus frame size */
#define OPUSENC_FRAME_SAMPLES 960

/* Beyond stereo, Opus wants the channels in the order of Vorbis (mapping family
 * 1), and the decoder expects the same. GPAC orders them by the bits of the
 * channel layout: left, right, centre, LFE, then the surrounds. Output channel ->
 * input channel, for 3.0, quad, 5.0 and 5.1. */
#define OPUSENC_MAX_CHANNELS	6
static const u8 opusenc_order[OPUSENC_MAX_CHANNELS + 1][OPUSENC_MAX_CHANNELS] = {
	{0}, {0}, {0, 1}, {0, 2, 1}, {0, 1, 2, 3}, {0, 2, 1, 3, 4}, {0, 2, 1, 4, 5, 3}
};

typedef struct
{
	/* opts */
	u32 bitrate;

	GF_FilterPid *ipid, *opid;
	u32 sample_rate, num_channels;
	u64 samples_done;
	/* samples_done starts at the time of the first packet, see opusenc_process */
	Bool started;
	Bool config_sent;

	/* one or the other: enc up to stereo, ms_enc beyond */
	OpusEncoder *enc;
	OpusMSEncoder *ms_enc;
	int nb_streams, nb_coupled;
	unsigned char mapping[OPUSENC_MAX_CHANNELS];

	s16 *pcm_buf;
	u32 pcm_buf_len, pcm_buf_alloc;
} GF_OpusEncCtx;

static GF_Err opusenc_send_config(GF_OpusEncCtx *ctx)
{
	GF_OpusConfig cfg;
	u8 *dsi;
	u32 dsi_size;
	GF_Err e;
	opus_int32 lookahead = 0;

	memset(&cfg, 0, sizeof(cfg));
	if (ctx->ms_enc)
		opus_multistream_encoder_ctl(ctx->ms_enc, OPUS_GET_LOOKAHEAD(&lookahead));
	else
		opus_encoder_ctl(ctx->enc, OPUS_GET_LOOKAHEAD(&lookahead));

	cfg.version = 1;
	cfg.OutputChannelCount = (u8)ctx->num_channels;
	cfg.PreSkip = (u16)lookahead;
	cfg.InputSampleRate = ctx->sample_rate;
	cfg.OutputGain = 0;
	if (ctx->ms_enc)
	{
		cfg.ChannelMappingFamily = 1;
		cfg.StreamCount = (u8)ctx->nb_streams;
		cfg.CoupledCount = (u8)ctx->nb_coupled;
		memcpy(cfg.ChannelMapping, ctx->mapping, ctx->num_channels);
	}

	dsi = NULL;
	dsi_size = 0;
	e = gf_odf_opus_cfg_write(&cfg, &dsi, &dsi_size);
	if (e != GF_OK)
	{
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[OpusEnc] Failed to write dOps config\n"));
		return e;
	}

	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_DECODER_CONFIG, &PROP_DATA_NO_COPY(dsi, dsi_size));

	/* what the encoder adds in front of the sound: the pre-skip tells a decoder
	 * to drop it, a negative delay tells the muxer, which writes an edit list */
	if (lookahead > 0)
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_DELAY, &PROP_LONGSINT(-(s64)lookahead));

	ctx->config_sent = GF_TRUE;
	return GF_OK;
}

static void opusenc_close(GF_OpusEncCtx *ctx)
{
	if (ctx->enc)
		opus_encoder_destroy(ctx->enc);
	ctx->enc = NULL;
	if (ctx->ms_enc)
		opus_multistream_encoder_destroy(ctx->ms_enc);
	ctx->ms_enc = NULL;
}

static GF_Err opusenc_setup(GF_OpusEncCtx *ctx)
{
	int error = 0;

	opusenc_close(ctx);

	if (!ctx->num_channels || (ctx->num_channels > OPUSENC_MAX_CHANNELS))
	{
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[OpusEnc] %u channels not supported\n", ctx->num_channels));
		return GF_NOT_SUPPORTED;
	}

	if (ctx->num_channels > 2)
		ctx->ms_enc = opus_multistream_surround_encoder_create(OPUSENC_TARGET_RATE, ctx->num_channels, 1,
			&ctx->nb_streams, &ctx->nb_coupled, ctx->mapping, OPUS_APPLICATION_AUDIO, &error);
	else
		ctx->enc = opus_encoder_create(OPUSENC_TARGET_RATE, ctx->num_channels, OPUS_APPLICATION_AUDIO, &error);
	if ((!ctx->enc && !ctx->ms_enc) || (error != OPUS_OK))
	{
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[OpusEnc] Failed to open encoder (%d)\n", error));
		return GF_IO_ERR;
	}

	/* the bitrate option is that of a stereo stream */
	if (ctx->ms_enc)
		opus_multistream_encoder_ctl(ctx->ms_enc, OPUS_SET_BITRATE(ctx->bitrate * 500 * ctx->num_channels));
	else
		opus_encoder_ctl(ctx->enc, OPUS_SET_BITRATE(ctx->bitrate * 1000));

	ctx->samples_done = 0;
	ctx->started = GF_FALSE;
	ctx->pcm_buf_len = 0;
	ctx->config_sent = GF_FALSE;
	return opusenc_send_config(ctx);
}

static GF_Err opusenc_configure_pid(GF_Filter *filter, GF_FilterPid *pid, Bool is_remove)
{
	const GF_PropertyValue *prop;
	GF_OpusEncCtx *ctx = (GF_OpusEncCtx *)gf_filter_get_udta(filter);

	if (is_remove)
	{
		if (ctx->opid)
		{
			gf_filter_pid_remove(ctx->opid);
			ctx->opid = NULL;
		}
		opusenc_close(ctx);
		ctx->ipid = NULL;
		return GF_OK;
	}
	if (!gf_filter_pid_check_caps(pid))
		return GF_NOT_SUPPORTED;

	ctx->ipid = pid;

	if (!ctx->opid)
	{
		ctx->opid = gf_filter_pid_new(filter);
	}
	gf_filter_pid_copy_properties(ctx->opid, ctx->ipid);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_CODECID, &PROP_UINT(GF_CODECID_OPUS));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_AUDIO_FORMAT, NULL);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_UNFRAMED, NULL);
	/* Packet times below are counted in samples at 48 kHz, so that is the
	 * output timescale - whatever the input's was. Copying the input's
	 * carried e.g. 24000 over from HE-AAC (whose timescale is its 24 kHz
	 * core rate, while faad outputs 48 kHz): every 20 ms frame then lasted
	 * 40 ms and the Opus track came out twice as long as the source. */
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_TIMESCALE, &PROP_UINT(OPUSENC_TARGET_RATE));

	gf_filter_set_name(filter, "encopus:libopus");

	prop = gf_filter_pid_get_property(pid, GF_PROP_PID_SAMPLE_RATE);
	if (!prop)
		return GF_OK;
	/* Opus only encodes at fixed rates (8/12/16/24/48kHz); this filter
	 * only supports sources already at 48kHz (matches this project's
	 * existing decoders, e.g. Vorbis) - no resampler is wired in */
	if (prop->value.uint != OPUSENC_TARGET_RATE)
	{
		gf_filter_pid_negotiate_property(pid, GF_PROP_PID_SAMPLE_RATE, &PROP_UINT(OPUSENC_TARGET_RATE));
		return GF_OK;
	}
	ctx->sample_rate = prop->value.uint;

	prop = gf_filter_pid_get_property(pid, GF_PROP_PID_NUM_CHANNELS);
	if (!prop)
		return GF_OK;
	ctx->num_channels = prop->value.uint;

	prop = gf_filter_pid_get_property(pid, GF_PROP_PID_AUDIO_FORMAT);
	if (prop && (prop->value.uint != GF_AUDIO_FMT_S16))
	{
		gf_filter_pid_negotiate_property(pid, GF_PROP_PID_AUDIO_FORMAT, &PROP_UINT(GF_AUDIO_FMT_S16));
		return GF_OK;
	}

	return opusenc_setup(ctx);
}

static GF_Err opusenc_encode_frame(GF_OpusEncCtx *ctx, const s16 *pcm)
{
	GF_FilterPacket *dst_pck;
	u8 *output;
	unsigned char packet[4000 * OPUSENC_MAX_CHANNELS];
	opus_int32 ret;

	if (ctx->ms_enc)
	{
		s16 ordered[OPUSENC_FRAME_SAMPLES * OPUSENC_MAX_CHANNELS];
		const u8 *order = opusenc_order[ctx->num_channels];
		u32 i, c;
		for (i = 0; i < OPUSENC_FRAME_SAMPLES; i++)
			for (c = 0; c < ctx->num_channels; c++)
				ordered[i * ctx->num_channels + c] = pcm[i * ctx->num_channels + order[c]];
		ret = opus_multistream_encode(ctx->ms_enc, ordered, OPUSENC_FRAME_SAMPLES, packet, sizeof(packet));
	}
	else
		ret = opus_encode(ctx->enc, pcm, OPUSENC_FRAME_SAMPLES, packet, 4000);
	if (ret < 0)
	{
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[OpusEnc] Encoding failed (%d)\n", ret));
		return GF_NON_COMPLIANT_BITSTREAM;
	}
	if (ret > 0)
	{
		dst_pck = gf_filter_pck_new_alloc(ctx->opid, ret, &output);
		if (dst_pck)
		{
			memcpy(output, packet, ret);
			gf_filter_pck_set_cts(dst_pck, ctx->samples_done);
			gf_filter_pck_set_duration(dst_pck, OPUSENC_FRAME_SAMPLES);
			gf_filter_pck_set_sap(dst_pck, GF_FILTER_SAP_1);
			gf_filter_pck_send(dst_pck);
		}
	}
	ctx->samples_done += OPUSENC_FRAME_SAMPLES;
	return GF_OK;
}

static GF_Err opusenc_process(GF_Filter *filter)
{
	GF_OpusEncCtx *ctx = (GF_OpusEncCtx *)gf_filter_get_udta(filter);
	GF_FilterPacket *pck;
	const u8 *in_data;
	u32 size, num_samples, frame_stride;

	frame_stride = OPUSENC_FRAME_SAMPLES * ctx->num_channels;

	pck = gf_filter_pid_get_packet(ctx->ipid);
	if (!pck)
	{
		if (gf_filter_pid_is_eos(ctx->ipid))
		{
			if ((ctx->enc || ctx->ms_enc) && (ctx->pcm_buf_len >= ctx->num_channels))
			{
				/* pad the last partial frame with silence */
				u32 pad = frame_stride - ctx->pcm_buf_len;
				memset(ctx->pcm_buf + ctx->pcm_buf_len, 0, pad * sizeof(s16));
				opusenc_encode_frame(ctx, ctx->pcm_buf);
				ctx->pcm_buf_len = 0;
			}
			gf_filter_pid_set_eos(ctx->opid);
			return GF_EOS;
		}
		return GF_OK;
	}

	if (!ctx->enc && !ctx->ms_enc)
	{
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_SERVICE_ERROR;
	}

	in_data = (const u8 *)gf_filter_pck_get_data(pck, &size);
	if (!in_data || !ctx->num_channels)
	{
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_OK;
	}

	/* Frames are counted from the time of the first packet, not from 0: the
	 * sound does not always start with the picture, and a transport stream
	 * starts anywhere on its clock. */
	if (!ctx->started)
	{
		u64 cts = gf_filter_pck_get_cts(pck);
		if (cts != GF_FILTER_NO_TS)
			ctx->samples_done = gf_timestamp_rescale(cts, gf_filter_pck_get_timescale(pck), OPUSENC_TARGET_RATE);
		ctx->started = GF_TRUE;
	}

	num_samples = (size / 2) / ctx->num_channels;
	{
		u32 needed = ctx->pcm_buf_len + num_samples * ctx->num_channels;
		if (needed > ctx->pcm_buf_alloc)
		{
			ctx->pcm_buf_alloc = needed + frame_stride;
			ctx->pcm_buf = (s16 *)gf_realloc(ctx->pcm_buf, ctx->pcm_buf_alloc * sizeof(s16));
		}
	}
	memcpy(ctx->pcm_buf + ctx->pcm_buf_len, in_data, num_samples * ctx->num_channels * sizeof(s16));
	ctx->pcm_buf_len += num_samples * ctx->num_channels;

	gf_filter_pid_drop_packet(ctx->ipid);

	while (ctx->pcm_buf_len >= frame_stride)
	{
		opusenc_encode_frame(ctx, ctx->pcm_buf);
		ctx->pcm_buf_len -= frame_stride;
		if (ctx->pcm_buf_len)
			memmove(ctx->pcm_buf, ctx->pcm_buf + frame_stride, ctx->pcm_buf_len * sizeof(s16));
	}

	return GF_OK;
}

static void opusenc_finalize(GF_Filter *filter)
{
	GF_OpusEncCtx *ctx = (GF_OpusEncCtx *)gf_filter_get_udta(filter);
	opusenc_close(ctx);
	if (ctx->pcm_buf)
		gf_free(ctx->pcm_buf);
}

static const GF_FilterCapability OpusEncCaps[] =
	{
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_AUDIO),
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, GF_CODECID_RAW),
		/* no sample format here: as a capability, S16 kept 8-bit PCM out, and an
		 * MP4 file got it as it was. opusenc_configure_pid asks for S16 instead. */
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_AUDIO),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_OPUS),
};

#define OFFS(_n) #_n, offsetof(GF_OpusEncCtx, _n)
static GF_FilterArgs OpusEncArgs[] =
	{
		{OFFS(bitrate), "target bitrate in kbps", GF_PROP_UINT, "96", NULL, GF_FS_ARG_HINT_ADVANCED},
		{0}};

GF_FilterRegister OpusEncRegister = {
	.name = "encopus",
	GF_FS_SET_DESCRIPTION("Opus audio encoder (native libopus)")
		GF_FS_SET_HELP("This filter encodes a raw S16 PCM audio PID (48kHz) to Opus by calling libopus's "
					   "native API directly.")
			.private_size = sizeof(GF_OpusEncCtx),
	.args = OpusEncArgs,
	SETCAPS(OpusEncCaps),
	.configure_pid = opusenc_configure_pid,
	.process = opusenc_process,
	.finalize = opusenc_finalize,
};

const GF_FilterRegister * EMSCRIPTEN_KEEPALIVE encopus_register(GF_FilterSession *session)
{
	return &OpusEncRegister;
}

#include "filter_register.h"
__attribute__((constructor))
void register_encopus(void) {
    gf_filter_auto_register("encopus", encopus_register);
}
