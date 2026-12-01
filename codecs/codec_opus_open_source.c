/*
 * Asterisk -- An open source telephony toolkit.
 *
 * Copyright (C) 2014, Lorenzo Miniero
 *
 * Lorenzo Miniero <lorenzo@meetecho.com>
 *
 * See http://www.asterisk.org for more information about
 * the Asterisk project. Please do not directly contact
 * any of the maintainers of this project for assistance;
 * the project provides a web site, mailing lists and IRC
 * channels for your use.
 *
 * This program is free software, distributed under the terms of
 * the GNU General Public License Version 2. See the LICENSE file
 * at the top of the source tree.
 */

/*! \file
 *
 * \brief Translate between signed linear and Opus (Open Codec)
 *
 * \author Lorenzo Miniero <lorenzo@meetecho.com>
 *
 * \note This work was motivated by Mozilla
 *
 * \ingroup codecs
 *
 * \extref https://opus-codec.org/docs/opus_api-1.5/
 *
 * 2026-11-30: ported to Asterisk 24 and libopus 1.5 (branch asterisk-24):
 * - format attributes are read through ast_format_attribute_get() of the core module
 *   res_format_attr_opus (the private struct copied before did not match its layout any more);
 * - codecs.conf ([opus], type=opus; the options of the binary codec_opus), applied to the encoder
 *   and to the cached format, so that Asterisk's own SDP advertises them (useinbandfec, usedtx, ...);
 * - the encoder is always mono (Asterisk's signed linear is mono; a stereo=1 peer gets a mono stream);
 * - loss detection in the decoder from the RTP sequence number and timestamp (as in asterisk-plc),
 *   no patch of main/translate.c needed: the last lost frame before a packet is recovered from the
 *   in-band FEC (LBRR) of that packet, earlier ones are concealed (deep PLC of libopus 1.5 with
 *   decoder complexity >= 5); duplicates and late packets are dropped;
 * - interpolated frames of a jitter buffer (native_plc) are concealed; after a DTX packet this gives
 *   Opus comfort noise. A timestamp jump without a sequence gap (DTX) is not filled when the next
 *   packet arrives (that audio would be late), only by a jitter buffer.
 * - libopus 1.5/1.6 (e.g. built statically into this module): Deep REDundancy (DRED) recovers older
 *   lost frames from the next packet (decoder; encoder with dred_duration); behind a jitter buffer
 *   one frame look-ahead, so its interpolated slots are recovered from the next packet's FEC/DRED;
 *   bandwidth extension for decoders to 48 kHz;
 * - a thread adapts the encoders' expected packet loss to the loss the peer reports via RTCP
 *   (adaptive_fec) and their frame size to the negotiated ptime.
 */

/*** MODULEINFO
	 <depend>opus</depend>
	 <conflict>codec_opus</conflict>
	 <defaultenabled>yes</defaultenabled>
	 <support_level>extended</support_level>
***/

#include "asterisk.h"

#include "asterisk/astobj2.h"           /* for ao2_ref */
#include "asterisk/cli.h"               /* for ast_cli_entry, ast_cli, etc */
#include "asterisk/codec.h"             /* for ast_codec_get */
#include "asterisk/config.h"            /* for ast_config_load, ast_variable_browse */
#include "asterisk/format.h"            /* for ast_format_attribute_get */
#include "asterisk/format_cache.h"      /* for ast_format_opus, ast_format_cache_set */
#include "asterisk/frame.h"             /* for ast_frame, etc */
#include "asterisk/linkedlists.h"       /* for AST_LIST_NEXT, etc */
#include "asterisk/lock.h"              /* for ast_rwlock_t, ast_atomic_fetchadd_int */
#include "asterisk/logger.h"            /* for ast_log, LOG_ERROR, etc */
#include "asterisk/module.h"
#include "asterisk/opus.h"              /* for CODEC_OPUS_ATTR_* */
#include "asterisk/channel.h"           /* for ast_channel_writetrans, iterators */
#include "asterisk/format_cap.h"        /* for ast_format_cap_get_format_framing */
#include "asterisk/rtp_engine.h"        /* for ast_rtp_instance_get_stats */
#include "asterisk/translate.h"         /* for ast_trans_pvt, etc */
#include "asterisk/utils.h"             /* for ARRAY_LEN, MIN */

#include <opus/opus.h>

/* Deep REDundancy (libopus 1.5+, built with --enable-dred): the API exists from 1.5 on */
#ifdef OPUS_SET_DRED_DURATION_REQUEST
#define HAVE_OPUS_DRED 1
#endif

#define OPUS_RATE       48000           /* RTP clock rate of Opus */
#define OPUS_SAMPLES    960             /* 20 ms at 48 kHz */
#define MAX_PACKET_MS   120             /* longest Opus packet */
#define MAX_CONCEAL_MS  1000            /* upper limit of max_conceal_ms */
#define DEC_BUFFER_MS   (MAX_PACKET_MS + MAX_CONCEAL_MS + 60)
#define ENC_BUFFER_MS   (MAX_PACKET_MS + 60)
#define MAX_BYTES       1500            /* encoder output per 20 ms frame */

/* Sample frame data */
#include "asterisk/slin.h"
#include "ex_opus.h"

static struct codec_usage {
	int encoder_id;
	int decoder_id;
	int encoders;
	int decoders;
	int fec_recovered;
	int dred_recovered;
	int lost_concealed;
	int loss_adapted;
	int concealed;
	int dropped;
} usage;

/* codecs.conf, section with type=opus (the one named [opus], else the first) */
struct opus_config {
	int packet_loss;        /* 0..100 */
	int complexity;         /* 0..10 encoder */
	int decoder_complexity; /* 0..10; >= 5 deep PLC, >= 6/7 LACE/NoLACE (libopus 1.5) */
	int max_bandwidth;      /* OPUS_BANDWIDTH_* */
	int signal;             /* OPUS_AUTO, OPUS_SIGNAL_VOICE, OPUS_SIGNAL_MUSIC */
	int application;        /* OPUS_APPLICATION_* */
	int max_playback_rate;  /* 8000..48000 */
	int bitrate;            /* OPUS_AUTO, OPUS_BITRATE_MAX or 500..512000 */
	int cbr;
	int fec;
	int dtx;
	int dred_duration;      /* encoder: DRED in 10 ms frames, 0 = off */
	int dred;               /* decoder: recover lost frames from the DRED of the next packet */
	int max_conceal_ms;     /* decoder: longest gap that is filled when the next packet arrives */
	int adaptive_fec;       /* encoder: packet_loss from the loss the peer reports (RTCP), ptime */
	int jb_lookahead;       /* decoder: behind a jitter buffer, one frame look-ahead for FEC/DRED */
	int bwe;                /* decoder at 48 kHz: bandwidth extension of wideband speech (libopus 1.6) */
};

static const struct opus_config default_config = {
	.packet_loss = 0,
	.complexity = 10,
	.decoder_complexity = 10,
	.max_bandwidth = OPUS_BANDWIDTH_FULLBAND,
	.signal = OPUS_AUTO,
	.application = OPUS_APPLICATION_VOIP,
	.max_playback_rate = 48000,
	.bitrate = OPUS_AUTO,
	.cbr = 0,
	.fec = 1,
	.dtx = 0,
	.dred_duration = 0,
	.dred = 1,
	.max_conceal_ms = 100,
	.adaptive_fec = 1,
	.jb_lookahead = 1,
	.bwe = 1,
};

static struct opus_config config;
AST_RWLOCK_DEFINE_STATIC(config_lock);

/*
 * The cached format "opus" before this module set its attributes, restored on unload; and the
 * function pointer 'samples_count' of the codec before this module was loaded.
 */
static struct ast_format *opus_format_previous;
static struct ast_codec *opus_codec;
static int (*opus_samples_previous)(struct ast_frame *frame);

/* loss detection from the RTP sequence number and timestamp (ms) of the frames (from asterisk-plc) */
struct opus_gap {
	int have_seq;
	unsigned short last_seq;
	int have_ts;
	long next_ts;   /* ms: timestamp the next frame should have */
	long last_len;  /* ms: length of the last frame (packet) */
	long plc_ms;    /* ms concealed for interpolated frames since the last packet */
	long max_ms;    /* a longer gap is an outage, not a loss */
};

struct opus_coder_pvt {
	OpusEncoder *enc;
	OpusDecoder *dec;
	int sampling_rate;
	int id;
	int framesize;          /* encoder: samples per frame (ptime) at sampling_rate */
	int packet_loss;        /* encoder: current OPUS_SET_PACKET_LOSS_PERC */
	int loss_floor;         /* encoder: packet_loss of codecs.conf */
	double loss_avg;        /* encoder: smoothed loss reported by the peer (percent) */
	unsigned int last_txcount, last_txploss;
	int have_stats;
	struct opus_gap gap;    /* decoder */
#ifdef HAVE_OPUS_DRED
	OpusDREDDecoder *dred_dec; /* decoder: allocated with the first loss */
	OpusDRED *dred;
	int dred_off;           /* not available in this libopus */
#endif
	int use_dred;
	/* decoder look-ahead behind a jitter buffer: one packet (or one empty slot) is held back */
	int jb_lookahead;       /* allowed (config) */
	int lookahead;          /* active: switched on with the first interpolated frame */
	int held_slot;          /* a slot without packet is held: recovered from the next packet */
	int pend_len;           /* a packet is held: decoded with the next frame */
	unsigned char pend[MAX_BYTES];
	int16_t buf[OPUS_RATE * ENC_BUFFER_MS / 1000]; /* encoder input */
};

/* ---- configuration ---- */

static int parse_bool(const char *v, int *out)
{
	if (ast_true(v)) {
		*out = 1;
	} else if (ast_false(v)) {
		*out = 0;
	} else {
		return -1;
	}
	return 0;
}

static int parse_range(const char *v, int lo, int hi, int *out)
{
	int n;

	if (sscanf(v, "%30d", &n) != 1 || n < lo || n > hi) {
		return -1;
	}
	*out = n;
	return 0;
}

static int config_option(struct opus_config *c, const char *name, const char *v)
{
	if (!strcasecmp(name, "type")) {
		return 0;
	} else if (!strcasecmp(name, "packet_loss")) {
		return parse_range(v, 0, 100, &c->packet_loss);
	} else if (!strcasecmp(name, "complexity")) {
		return parse_range(v, 0, 10, &c->complexity);
	} else if (!strcasecmp(name, "decoder_complexity")) {
		return parse_range(v, 0, 10, &c->decoder_complexity);
	} else if (!strcasecmp(name, "max_bandwidth")) {
		if (!strcasecmp(v, "narrow")) {
			c->max_bandwidth = OPUS_BANDWIDTH_NARROWBAND;
		} else if (!strcasecmp(v, "medium")) {
			c->max_bandwidth = OPUS_BANDWIDTH_MEDIUMBAND;
		} else if (!strcasecmp(v, "wide")) {
			c->max_bandwidth = OPUS_BANDWIDTH_WIDEBAND;
		} else if (!strcasecmp(v, "super_wide")) {
			c->max_bandwidth = OPUS_BANDWIDTH_SUPERWIDEBAND;
		} else if (!strcasecmp(v, "full")) {
			c->max_bandwidth = OPUS_BANDWIDTH_FULLBAND;
		} else {
			return -1;
		}
		return 0;
	} else if (!strcasecmp(name, "signal")) {
		if (!strcasecmp(v, "auto")) {
			c->signal = OPUS_AUTO;
		} else if (!strcasecmp(v, "voice")) {
			c->signal = OPUS_SIGNAL_VOICE;
		} else if (!strcasecmp(v, "music")) {
			c->signal = OPUS_SIGNAL_MUSIC;
		} else {
			return -1;
		}
		return 0;
	} else if (!strcasecmp(name, "application")) {
		if (!strcasecmp(v, "voip")) {
			c->application = OPUS_APPLICATION_VOIP;
		} else if (!strcasecmp(v, "audio")) {
			c->application = OPUS_APPLICATION_AUDIO;
		} else if (!strcasecmp(v, "low_delay")) {
			c->application = OPUS_APPLICATION_RESTRICTED_LOWDELAY;
		} else {
			return -1;
		}
		return 0;
	} else if (!strcasecmp(name, "max_playback_rate")) {
		return parse_range(v, 8000, 48000, &c->max_playback_rate);
	} else if (!strcasecmp(name, "bitrate")) {
		if (!strcasecmp(v, "auto")) {
			c->bitrate = OPUS_AUTO;
			return 0;
		} else if (!strcasecmp(v, "max")) {
			c->bitrate = OPUS_BITRATE_MAX;
			return 0;
		}
		return parse_range(v, 500, 512000, &c->bitrate);
	} else if (!strcasecmp(name, "cbr")) {
		return parse_bool(v, &c->cbr);
	} else if (!strcasecmp(name, "fec")) {
		return parse_bool(v, &c->fec);
	} else if (!strcasecmp(name, "dtx")) {
		return parse_bool(v, &c->dtx);
	} else if (!strcasecmp(name, "dred_duration")) {
		return parse_range(v, 0, 100, &c->dred_duration);
	} else if (!strcasecmp(name, "dred")) {
		return parse_bool(v, &c->dred);
	} else if (!strcasecmp(name, "max_conceal_ms")) {
		return parse_range(v, 0, MAX_CONCEAL_MS, &c->max_conceal_ms);
	} else if (!strcasecmp(name, "adaptive_fec")) {
		return parse_bool(v, &c->adaptive_fec);
	} else if (!strcasecmp(name, "jb_lookahead")) {
		return parse_bool(v, &c->jb_lookahead);
	} else if (!strcasecmp(name, "bwe")) {
		return parse_bool(v, &c->bwe);
	}
	return -1;
}

static void config_load(void)
{
	struct ast_flags flags = { 0 };
	struct opus_config c = default_config;
	struct ast_config *cfg = ast_config_load("codecs.conf", flags);
	const char *section = NULL;

	if (cfg && cfg != CONFIG_STATUS_FILEINVALID) {
		const char *cat = NULL;

		while ((cat = ast_category_browse(cfg, cat))) {
			const char *type = ast_variable_retrieve(cfg, cat, "type");

			if (type && !strcasecmp(type, "opus") && (!section || !strcasecmp(cat, "opus"))) {
				section = cat;
			}
		}
		if (section) {
			struct ast_variable *v;

			for (v = ast_variable_browse(cfg, section); v; v = v->next) {
				if (config_option(&c, v->name, v->value)) {
					ast_log(LOG_WARNING, "codecs.conf [%s]: invalid %s = %s, ignored\n", section, v->name, v->value);
				}
			}
		}
	}
	ast_rwlock_wrlock(&config_lock);
	config = c;
	ast_rwlock_unlock(&config_lock);
	ast_debug(1, "Opus configuration from %s\n", section ? section : "the defaults");
	if (cfg && cfg != CONFIG_STATUS_FILEINVALID) {
		ast_config_destroy(cfg);
	}
}

static struct opus_config config_get(void)
{
	struct opus_config c;

	ast_rwlock_rdlock(&config_lock);
	c = config;
	ast_rwlock_unlock(&config_lock);
	return c;
}

/*
 * Our side of the SDP: the cached format "opus" gets the attributes of codecs.conf. Endpoints
 * (pjsip.conf allow=opus) pick it up when their configuration is (re)loaded; the module loads
 * before res_pjsip for that reason. The core's getjoint() then enables FEC only if both sides want
 * it, DTX and CBR if one side asks for it, and takes the lower maxplaybackrate/maxaveragebitrate.
 */
static void format_attributes_set(void)
{
	const struct opus_config c = config_get();
	struct ast_format *base = opus_format_previous, *f = NULL, *tmp;
	char v[16];
	const struct {
		const char *name;
		int value;
	} attrs[] = {
		{ CODEC_OPUS_ATTR_MAX_PLAYBACK_RATE, c.max_playback_rate },
		{ CODEC_OPUS_ATTR_SPROP_MAX_CAPTURE_RATE, c.max_playback_rate },
		{ CODEC_OPUS_ATTR_MAX_AVERAGE_BITRATE, c.bitrate }, /* only a fixed bitrate (skipped below) */
		{ CODEC_OPUS_ATTR_CBR, c.cbr },
		{ CODEC_OPUS_ATTR_FEC, c.fec },
		{ CODEC_OPUS_ATTR_DTX, c.dtx },
	};
	int i;

	if (!base) {
		return;
	}
	for (i = 0; i < ARRAY_LEN(attrs); i++) {
		if (!strcmp(attrs[i].name, CODEC_OPUS_ATTR_MAX_AVERAGE_BITRATE) && attrs[i].value <= 0) {
			continue; /* auto/max: no maxaveragebitrate in the SDP */
		}
		snprintf(v, sizeof(v), "%d", attrs[i].value);
		tmp = ast_format_attribute_set(f ? f : base, attrs[i].name, v);
		ao2_cleanup(f);
		f = tmp;
		if (!f) {
			ast_log(LOG_WARNING, "Opus: cannot set the format attribute %s\n", attrs[i].name);
			return;
		}
	}
	ast_format_cache_set(f);
	ao2_ref(f, -1);
}

/* an integer attribute of the negotiated format, or dflt */
static int attr_int(const struct ast_format *format, const char *name, int dflt)
{
	const int *v = format ? ast_format_attribute_get(format, name) : NULL;

	return v ? *v : dflt;
}

/* ---- encoder ---- */

static int bandwidth_for(int rate)
{
	return rate <= 8000 ? OPUS_BANDWIDTH_NARROWBAND : rate <= 12000 ? OPUS_BANDWIDTH_MEDIUMBAND
		: rate <= 16000 ? OPUS_BANDWIDTH_WIDEBAND : rate <= 24000 ? OPUS_BANDWIDTH_SUPERWIDEBAND
		: OPUS_BANDWIDTH_FULLBAND;
}

static int lintoopus_new(struct ast_trans_pvt *pvt)
{
	struct opus_coder_pvt *opvt = pvt->pvt;
	const struct opus_config c = config_get();
	const struct ast_format *dst = pvt->explicit_dst;
	const int rate = pvt->t->src_codec.sample_rate;
	/* the negotiated (joint) attributes: what the peer's decoder accepts */
	const int playrate = attr_int(dst, CODEC_OPUS_ATTR_MAX_PLAYBACK_RATE, c.max_playback_rate);
	const int maxbitrate = attr_int(dst, CODEC_OPUS_ATTR_MAX_AVERAGE_BITRATE, -1);
	const int cbr = attr_int(dst, CODEC_OPUS_ATTR_CBR, c.cbr) || c.cbr;
	const int fec = attr_int(dst, CODEC_OPUS_ATTR_FEC, c.fec);
	const int dtx = attr_int(dst, CODEC_OPUS_ATTR_DTX, c.dtx);
	int bandwidth = MIN(c.max_bandwidth, bandwidth_for(MIN(rate, MIN(playrate, c.max_playback_rate))));
	int bitrate = c.bitrate;
	int status;

	opvt->enc = opus_encoder_create(rate, 1, c.application, &status);
	if (status != OPUS_OK) {
		ast_log(LOG_ERROR, "Error creating the Opus encoder: %s\n", opus_strerror(status));
		return -1;
	}
	if (maxbitrate > 0 && (bitrate <= 0 || bitrate > maxbitrate)) {
		bitrate = maxbitrate; /* the peer asked for at most this (maxaveragebitrate) */
	}
	opus_encoder_ctl(opvt->enc, OPUS_SET_MAX_BANDWIDTH(bandwidth));
	opus_encoder_ctl(opvt->enc, OPUS_SET_BITRATE(bitrate));
	opus_encoder_ctl(opvt->enc, OPUS_SET_VBR(!cbr));
	opus_encoder_ctl(opvt->enc, OPUS_SET_INBAND_FEC(fec));
	opus_encoder_ctl(opvt->enc, OPUS_SET_PACKET_LOSS_PERC(c.packet_loss));
	opvt->packet_loss = opvt->loss_floor = c.packet_loss;
	opus_encoder_ctl(opvt->enc, OPUS_SET_DTX(dtx));
	opus_encoder_ctl(opvt->enc, OPUS_SET_COMPLEXITY(c.complexity));
	opus_encoder_ctl(opvt->enc, OPUS_SET_SIGNAL(c.signal));
#ifdef HAVE_OPUS_DRED
	if (c.dred_duration > 0) {
		status = opus_encoder_ctl(opvt->enc, OPUS_SET_DRED_DURATION(c.dred_duration));
		if (status != OPUS_OK) {
			ast_log(LOG_WARNING, "Opus encoder: DRED not available (%s)\n", opus_strerror(status));
		}
	}
#endif

	opvt->sampling_rate = rate;
	opvt->framesize = rate / 50;
	opvt->id = ast_atomic_fetchadd_int(&usage.encoder_id, 1) + 1;
	ast_atomic_fetchadd_int(&usage.encoders, +1);

	ast_debug(3, "Created encoder #%d (slin%d -> opus): bandwidth %d, bitrate %d, %s, fec %d (loss %d%%), dtx %d\n",
		opvt->id, rate, bandwidth, bitrate, cbr ? "cbr" : "vbr", fec, c.packet_loss, dtx);
	return 0;
}

static int lintoopus_framein(struct ast_trans_pvt *pvt, struct ast_frame *f)
{
	struct opus_coder_pvt *opvt = pvt->pvt;

	/* the core checked pvt->samples + f->samples against buffer_samples */
	memcpy(opvt->buf + pvt->samples, f->data.ptr, f->datalen);
	pvt->samples += f->samples;
	return 0;
}

static struct ast_frame *lintoopus_frameout(struct ast_trans_pvt *pvt)
{
	struct opus_coder_pvt *opvt = pvt->pvt;
	struct ast_frame *result = NULL, *last = NULL;
	int samples = 0; /* consumed input samples */

	while (pvt->samples >= opvt->framesize) {
		/* status is either error or output bytes */
		const int status = opus_encode(opvt->enc, opvt->buf + samples, opvt->framesize,
			pvt->outbuf.uc, MAX_BYTES);
		struct ast_frame *current;

		samples += opvt->framesize;
		pvt->samples -= opvt->framesize;

		if (status < 0) {
			ast_log(LOG_ERROR, "Error encoding the Opus frame: %s\n", opus_strerror(status));
			continue;
		}
		/* with DTX, the encoder gives 1-2 byte packets for silence: those are not sent */
		current = ast_trans_frameout(pvt, status <= 2 ? 0 : status,
			opvt->framesize * (OPUS_RATE / opvt->sampling_rate)); /* all input rates divide 48000 */
		if (!current) {
			continue;
		} else if (last) {
			AST_LIST_NEXT(last, frame_list) = current;
		} else {
			result = current;
		}
		last = current;
	}

	/* Move the data at the end of the buffer to the front */
	if (samples) {
		memmove(opvt->buf, opvt->buf + samples, pvt->samples * sizeof(int16_t));
	}
	return result;
}

static void lintoopus_destroy(struct ast_trans_pvt *pvt)
{
	struct opus_coder_pvt *opvt = pvt->pvt;

	if (!opvt || !opvt->enc) {
		return;
	}
	opus_encoder_destroy(opvt->enc);
	opvt->enc = NULL;
	ast_atomic_fetchadd_int(&usage.encoders, -1);
	ast_debug(3, "Destroyed encoder #%d (slin%d -> opus)\n", opvt->id, opvt->sampling_rate);
}

/* ---- decoder ---- */

/*
 * A received frame: returns the milliseconds lost before it, or -1 if it is a duplicate or arrived
 * too late (its time has passed: drop it). has_ts is 0 for frames without RTP timing (the sample
 * frames of the translator cost calculation): nothing is detected. A timestamp jump without a
 * sequence gap is DTX and gives 0.
 */
static long gap_check(struct opus_gap *g, int has_ts, unsigned short seqno, long ts, long len)
{
	long lost_packets = 0, lost = 0;

	if (!has_ts) {
		return 0;
	}
	if (g->have_seq) {
		short d = (short) (seqno - g->last_seq);

		if (d <= 0 && d > -100) {
			/* duplicate or late, unless the timestamp moves on (a sender with a constant number) */
			if (!g->have_ts || ts < g->next_ts - g->last_len / 2) {
				return -1;
			}
			d = 1;
		}
		if (d > 1) {
			lost_packets = d - 1;
		}
	}
	g->have_seq = 1;
	g->last_seq = seqno;

	if (g->have_ts) {
		const long gap = ts - g->next_ts;

		if (gap < -g->max_ms || gap > 60000) {
			lost_packets = 0; /* timestamp jump (new stream, resync) */
		} else if (lost_packets) {
			/* the timestamp limits it: several frames per packet, or a sender that skips numbers */
			lost = lost_packets * g->last_len;
			if (lost > gap) {
				lost = gap > 0 ? gap : 0;
			}
		}
	}
	lost -= g->plc_ms; /* already concealed for interpolated frames of a jitter buffer */
	if (lost < 0 || lost > g->max_ms) {
		lost = 0; /* nothing left, or an outage, not a loss: do not stretch the stream */
	}
	g->plc_ms = 0;
	g->have_ts = 1;
	g->next_ts = ts + len;
	g->last_len = len > 0 ? len : 20;
	return lost;
}

static int opustolin_new(struct ast_trans_pvt *pvt)
{
	struct opus_coder_pvt *opvt = pvt->pvt;
	const struct opus_config c = config_get();
	int status;

	opvt->sampling_rate = pvt->t->dst_codec.sample_rate;
	/* mono: a stereo stream is mixed down by the decoder */
	opvt->dec = opus_decoder_create(opvt->sampling_rate, 1, &status);
	if (status != OPUS_OK) {
		ast_log(LOG_ERROR, "Error creating the Opus decoder: %s\n", opus_strerror(status));
		return -1;
	}
	/* libopus 1.5: >= 5 deep PLC, >= 6 LACE, >= 7 NoLACE, if built with them; older ones ignore it */
	status = opus_decoder_ctl(opvt->dec, OPUS_SET_COMPLEXITY(c.decoder_complexity));
	if (status != OPUS_OK) {
		ast_debug(3, "Opus decoder complexity %d: %s\n", c.decoder_complexity, opus_strerror(status));
	}
	memset(&opvt->gap, 0, sizeof(opvt->gap));
	opvt->gap.max_ms = c.max_conceal_ms;
	opvt->use_dred = c.dred;
	opvt->jb_lookahead = c.jb_lookahead;
#ifdef OPUS_SET_OSCE_BWE_REQUEST
	if (opvt->sampling_rate == 48000 && c.bwe) {
		status = opus_decoder_ctl(opvt->dec, OPUS_SET_OSCE_BWE(1));
		if (status != OPUS_OK) {
			ast_debug(3, "Opus decoder #%d: no bandwidth extension (%s)\n", opvt->id, opus_strerror(status));
		}
	}
#endif
	opvt->id = ast_atomic_fetchadd_int(&usage.decoder_id, 1) + 1;
	ast_atomic_fetchadd_int(&usage.decoders, +1);

	ast_debug(3, "Created decoder #%d (opus -> slin%d)\n", opvt->id, opvt->sampling_rate);
	return 0;
}

/* decode into the output buffer: data NULL = conceal, fec = recover from the LBRR of data */
static int decode(struct ast_trans_pvt *pvt, const unsigned char *data, int len, int samples, int fec)
{
	struct opus_coder_pvt *opvt = pvt->pvt;
	int status;

	if (samples <= 0 || pvt->samples + samples > pvt->t->buffer_samples) {
		return 0;
	}
	status = opus_decode(opvt->dec, data, len, pvt->outbuf.i16 + pvt->samples, samples, fec);
	if (status < 0) {
		ast_log(LOG_ERROR, "Error decoding the Opus frame: %s\n", opus_strerror(status));
		return status;
	}
	pvt->samples += status;
	pvt->datalen += status * sizeof(int16_t);
	return status;
}

/* conceal samples (multiple of 2.5 ms), in steps of at most 20 ms */
static void conceal(struct ast_trans_pvt *pvt, int samples)
{
	struct opus_coder_pvt *opvt = pvt->pvt;
	const int step = opvt->sampling_rate / 50, unit = opvt->sampling_rate / 400;

	samples -= samples % unit;
	while (samples > 0) {
		const int n = MIN(samples, step);

		if (decode(pvt, NULL, 0, n, 0) <= 0) {
			break;
		}
		samples -= n;
	}
}

#ifdef HAVE_OPUS_DRED
/* decode samples from the DRED of the packet last parsed, offset samples before that packet */
static int dred_decode(struct ast_trans_pvt *pvt, int offset, int samples)
{
	struct opus_coder_pvt *opvt = pvt->pvt;
	int status;

	if (samples <= 0 || pvt->samples + samples > pvt->t->buffer_samples) {
		return 0;
	}
	status = opus_decoder_dred_decode(opvt->dec, opvt->dred, offset, pvt->outbuf.i16 + pvt->samples, samples);
	if (status < 0) {
		ast_debug(3, "Opus decoder #%d: DRED decode: %s\n", opvt->id, opus_strerror(status));
		return status;
	}
	pvt->samples += status;
	pvt->datalen += status * sizeof(int16_t);
	return status;
}

static void dred_alloc(struct opus_coder_pvt *opvt)
{
	int err = OPUS_OK;

	opvt->dred_dec = opus_dred_decoder_create(&err);
	if (err == OPUS_OK) {
		opvt->dred = opus_dred_alloc(&err);
	}
	if (err != OPUS_OK) {
		ast_debug(1, "Opus decoder #%d: no DRED (%s)\n", opvt->id, opus_strerror(err));
		if (opvt->dred_dec) {
			opus_dred_decoder_destroy(opvt->dred_dec);
			opvt->dred_dec = NULL;
		}
		opvt->dred_off = 1;
	}
}
#endif

/*
 * lost samples before the packet f (detected from the RTP sequence number/timestamp), in frames of the
 * last packet's duration, oldest first: the frame right before f from the in-band FEC (LBRR) of f,
 * older ones from the Deep REDundancy (DRED) of f, the rest concealed (deep PLC). The order of
 * libopus' opus_demo.
 */
static void recover(struct ast_trans_pvt *pvt, const unsigned char *data, int len, int lost)
{
	struct opus_coder_pvt *opvt = pvt->pvt;
	const int unit = opvt->sampling_rate / 400;
	opus_int32 frame = 0;
	int lbrr = 1, dred_avail = 0;

	lost -= lost % unit;
	opus_decoder_ctl(opvt->dec, OPUS_GET_LAST_PACKET_DURATION(&frame));
	if (frame <= 0) {
		frame = opvt->sampling_rate / 50;
	}
#ifdef HAVE_OPUS_DRED
	lbrr = opus_packet_has_lbrr(data, len) > 0;
	if (opvt->use_dred && lost > (lbrr ? frame : 0)) {
		if (!opvt->dred_dec && !opvt->dred_off) {
			dred_alloc(opvt);
		}
		if (opvt->dred_dec) {
			int dred_end = 0;
			const int ret = opus_dred_parse(opvt->dred_dec, opvt->dred, data, len,
				MIN(lost, opvt->sampling_rate), opvt->sampling_rate, &dred_end, 0);

			dred_avail = ret > 0 ? ret : 0;
		}
	}
#endif
	while (lost > 0) {
		const int n = MIN(lost, frame);
		int done = 0;

		if (lost <= frame && lbrr) {
			if ((done = decode(pvt, data, len, n, 1) > 0)) {
				ast_atomic_fetchadd_int(&usage.fec_recovered, 1);
			}
		}
#ifdef HAVE_OPUS_DRED
		else if (dred_avail > 0) {
			if ((done = dred_decode(pvt, lost, n) > 0)) {
				ast_atomic_fetchadd_int(&usage.dred_recovered, 1);
			}
		}
#endif
		if (!done) {
			conceal(pvt, n);
			ast_atomic_fetchadd_int(&usage.lost_concealed, 1);
		}
		lost -= n;
	}
}

static int opustolin_framein(struct ast_trans_pvt *pvt, struct ast_frame *f)
{
	struct opus_coder_pvt *opvt = pvt->pvt;
	const int rate = opvt->sampling_rate;
	long ms;

	if (!f->datalen || !f->data.ptr) {
		/* interpolated frame of a jitter buffer (native_plc), or the null frame of a lost one */
		int n = (int) ((long) f->samples * rate / OPUS_RATE);

		if (n <= 0) {
			n = rate / 50;
		}
		ast_debug(5, "decoder #%d: interpolated frame, %d samples (look-ahead %d, held packet %d, held slot %d)\n",
			opvt->id, f->samples, opvt->lookahead, opvt->pend_len, opvt->held_slot);
		opvt->gap.plc_ms += n * 1000L / rate;
		ast_atomic_fetchadd_int(&usage.concealed, 1);
		if (opvt->lookahead && opvt->pend_len) {
			/* play the held packet; this slot is held until the next packet (its FEC/DRED) */
			decode(pvt, opvt->pend, opvt->pend_len, rate * MAX_PACKET_MS / 1000, 0);
			opvt->pend_len = 0;
			opvt->held_slot = 1;
		} else {
			/* the slot held before (or this one) cannot wait longer: conceal it */
			conceal(pvt, n);
			if (opvt->jb_lookahead && !opvt->lookahead) {
				/*
				 * Switch to look-ahead: from now on one frame behind. The concealed slot is recovered
				 * once more from the next packet - once per call, 20 ms more delay.
				 */
				opvt->lookahead = 1;
				opvt->held_slot = 1;
				ast_debug(3, "Opus decoder #%d: jitter buffer -> look-ahead of one frame\n", opvt->id);
			}
		}
		return 0;
	}

	ms = gap_check(&opvt->gap, ast_test_flag(f, AST_FRFLAG_HAS_TIMING_INFO), f->seqno, f->ts, f->len);
	ast_debug(5, "decoder #%d: seq %d ts %ld len %ld bytes %d samples %d timing %d -> lost %ld ms\n", opvt->id,
		f->seqno, f->ts, f->len, f->datalen, f->samples, ast_test_flag(f, AST_FRFLAG_HAS_TIMING_INFO) ? 1 : 0, ms);
	if (ms < 0) {
		ast_atomic_fetchadd_int(&usage.dropped, 1);
		return 0;
	}
	if (opvt->lookahead) {
		if (opvt->pend_len) {
			decode(pvt, opvt->pend, opvt->pend_len, rate * MAX_PACKET_MS / 1000, 0);
			opvt->pend_len = 0;
		}
		if (opvt->held_slot || ms > 0) {
			/* the held slot plus what was lost without interpolation, from this packet's FEC/DRED */
			recover(pvt, f->data.ptr, f->datalen,
				(int) (ms * rate / 1000) + (opvt->held_slot ? (int) (opvt->gap.last_len * rate / 1000) : 0));
			opvt->held_slot = 0;
		}
		if (f->datalen <= sizeof(opvt->pend)) {
			memcpy(opvt->pend, f->data.ptr, f->datalen);
			opvt->pend_len = f->datalen;
		} else {
			decode(pvt, f->data.ptr, f->datalen, rate * MAX_PACKET_MS / 1000, 0);
		}
		return 0;
	}
	if (ms > 0) {
		recover(pvt, f->data.ptr, f->datalen, (int) (ms * rate / 1000));
	}
	decode(pvt, f->data.ptr, f->datalen, rate * MAX_PACKET_MS / 1000, 0);
	return 0;
}

static void opustolin_destroy(struct ast_trans_pvt *pvt)
{
	struct opus_coder_pvt *opvt = pvt->pvt;

	if (!opvt || !opvt->dec) {
		return;
	}
	opus_decoder_destroy(opvt->dec);
	opvt->dec = NULL;
#ifdef HAVE_OPUS_DRED
	if (opvt->dred) {
		opus_dred_free(opvt->dred);
		opvt->dred = NULL;
	}
	if (opvt->dred_dec) {
		opus_dred_decoder_destroy(opvt->dred_dec);
		opvt->dred_dec = NULL;
	}
#endif
	ast_atomic_fetchadd_int(&usage.decoders, -1);
	ast_debug(3, "Destroyed decoder #%d (opus -> slin%d)\n", opvt->id, opvt->sampling_rate);
}

/* ---- CLI ---- */

static const char *bandwidth_name(int bw)
{
	switch (bw) {
	case OPUS_BANDWIDTH_NARROWBAND: return "narrow";
	case OPUS_BANDWIDTH_MEDIUMBAND: return "medium";
	case OPUS_BANDWIDTH_WIDEBAND: return "wide";
	case OPUS_BANDWIDTH_SUPERWIDEBAND: return "super_wide";
	default: return "full";
	}
}

static char *handle_cli_opus_show(struct ast_cli_entry *e, int cmd, struct ast_cli_args *a)
{
	struct codec_usage copy;
	struct opus_config c;

	switch (cmd) {
	case CLI_INIT:
		e->command = "opus show";
		e->usage =
			"Usage: opus show\n"
			"       Displays Opus encoder/decoder utilization and configuration.\n";
		return NULL;
	case CLI_GENERATE:
		return NULL;
	}

	if (a->argc != 2) {
		return CLI_SHOWUSAGE;
	}

	copy = usage;
	c = config_get();
	ast_cli(a->fd, "%d/%d encoders/decoders are in use.\n", copy.encoders, copy.decoders);
	ast_cli(a->fd, "libopus:            %s\n", opus_get_version_string());
	ast_cli(a->fd, "Lost frames:        %d from FEC, %d from DRED, %d concealed; jitter buffer: %d interpolated frames concealed; dropped: %d late/duplicate\n",
		copy.fec_recovered, copy.dred_recovered, copy.lost_concealed, copy.concealed, copy.dropped);
	ast_cli(a->fd, "Encoder:            complexity %d, max_bandwidth %s, max_playback_rate %d, bitrate %s%d, %s, "
		"fec %s (packet_loss %d%%), dtx %s, signal %s, application %s\n",
		c.complexity, bandwidth_name(c.max_bandwidth), c.max_playback_rate,
		c.bitrate == OPUS_AUTO ? "auto " : c.bitrate == OPUS_BITRATE_MAX ? "max " : "",
		c.bitrate > 0 ? c.bitrate : 0, c.cbr ? "cbr" : "vbr", AST_YESNO(c.fec), c.packet_loss, AST_YESNO(c.dtx),
		c.signal == OPUS_SIGNAL_VOICE ? "voice" : c.signal == OPUS_SIGNAL_MUSIC ? "music" : "auto",
		c.application == OPUS_APPLICATION_AUDIO ? "audio"
			: c.application == OPUS_APPLICATION_RESTRICTED_LOWDELAY ? "low_delay" : "voip");
	ast_cli(a->fd, "Encoder DRED:       %d ms; adaptive_fec %s (packet_loss adapted %d times)\n", c.dred_duration * 10,
		AST_YESNO(c.adaptive_fec), copy.loss_adapted);
	ast_cli(a->fd, "Decoder:            complexity %d, jb_lookahead %s, bwe %s, dred %s, max_conceal_ms %d\n",
		c.decoder_complexity, AST_YESNO(c.jb_lookahead), AST_YESNO(c.bwe),
#ifdef HAVE_OPUS_DRED
		AST_YESNO(c.dred),
#else
		"not in this libopus",
#endif
		c.max_conceal_ms);
	return CLI_SUCCESS;
}

static struct ast_cli_entry cli[] = {
	AST_CLI_DEFINE(handle_cli_opus_show, "Display Opus codec utilization and configuration.")
};

/* ---- translators ---- */

#define DEC_SAMPLES(rate) ((rate) * DEC_BUFFER_MS / 1000)
#define ENC_SAMPLES(rate) ((rate) * ENC_BUFFER_MS / 1000)

#define OPUS_DECODER(var, rate, cost) \
static struct ast_translator var = { \
	.table_cost = cost, \
	.name = #var, \
	.src_codec = { .name = "opus", .type = AST_MEDIA_TYPE_AUDIO, .sample_rate = OPUS_RATE, }, \
	.dst_codec = { .name = "slin", .type = AST_MEDIA_TYPE_AUDIO, .sample_rate = rate, }, \
	.format = rate == 8000 ? "slin" : "slin" #rate, \
	.newpvt = opustolin_new, \
	.framein = opustolin_framein, \
	.destroy = opustolin_destroy, \
	.sample = opus_sample, \
	.desc_size = sizeof(struct opus_coder_pvt), \
	.buffer_samples = DEC_SAMPLES(rate), \
	.buf_size = DEC_SAMPLES(rate) * sizeof(int16_t), \
	.native_plc = 1, \
}

#define OPUS_ENCODER(var, rate, cost, sample_fn) \
static struct ast_translator var = { \
	.table_cost = cost, \
	.name = #var, \
	.src_codec = { .name = "slin", .type = AST_MEDIA_TYPE_AUDIO, .sample_rate = rate, }, \
	.dst_codec = { .name = "opus", .type = AST_MEDIA_TYPE_AUDIO, .sample_rate = OPUS_RATE, }, \
	.format = "opus", \
	.newpvt = lintoopus_new, \
	.framein = lintoopus_framein, \
	.frameout = lintoopus_frameout, \
	.destroy = lintoopus_destroy, \
	.sample = sample_fn, \
	.desc_size = sizeof(struct opus_coder_pvt), \
	.buffer_samples = ENC_SAMPLES(rate), \
	.buf_size = MAX_BYTES, \
}

OPUS_DECODER(opustolin, 8000, AST_TRANS_COST_LY_LL_ORIGSAMP);
OPUS_DECODER(opustolin12, 12000, AST_TRANS_COST_LY_LL_ORIGSAMP - 1);
OPUS_DECODER(opustolin16, 16000, AST_TRANS_COST_LY_LL_ORIGSAMP - 2);
OPUS_DECODER(opustolin24, 24000, AST_TRANS_COST_LY_LL_ORIGSAMP - 4);
OPUS_DECODER(opustolin48, 48000, AST_TRANS_COST_LY_LL_ORIGSAMP - 8);
OPUS_ENCODER(lintoopus, 8000, AST_TRANS_COST_LL_LY_ORIGSAMP, slin8_sample);
OPUS_ENCODER(lin12toopus, 12000, AST_TRANS_COST_LL_LY_ORIGSAMP - 1, NULL);
OPUS_ENCODER(lin16toopus, 16000, AST_TRANS_COST_LL_LY_ORIGSAMP - 2, slin16_sample);
OPUS_ENCODER(lin24toopus, 24000, AST_TRANS_COST_LL_LY_ORIGSAMP - 4, NULL);
OPUS_ENCODER(lin48toopus, 48000, AST_TRANS_COST_LL_LY_ORIGSAMP - 8, NULL);

static struct ast_translator *translators[] = {
	&opustolin, &opustolin12, &opustolin16, &opustolin24, &opustolin48,
	&lintoopus, &lin12toopus, &lin16toopus, &lin24toopus, &lin48toopus,
};

/* ---- adaptive FEC (loss reported by the peer via RTCP) and ptime ---- */

#define TUNE_INTERVAL_MS 2000
#define TUNE_WINDOW      5       /* polls per loss window (10 s): RTCP reports arrive every ~5 s */

static pthread_t tune_thread_id = AST_PTHREADT_NULL;
AST_MUTEX_DEFINE_STATIC(tune_lock);
static ast_cond_t tune_cond;
static int tune_stop;

/*
 * Our encoder at the end of the channel's write path: the frame size from the negotiated ptime
 * (framing), and OPUS_SET_PACKET_LOSS_PERC from the loss the peer reports in its RTCP receiver
 * reports (txploss/txcount of the RTP instance), at least packet_loss of codecs.conf. With enough
 * loss and bitrate, libopus spends more on FEC and (dred_duration) on DRED. Under the channel lock,
 * like ast_write() which runs the encoder.
 */
static void tune_channel(struct ast_channel *chan, const struct opus_config *c)
{
	struct opus_coder_pvt *opvt = NULL;
	struct ast_trans_pvt *p;
	struct ast_rtp_glue *glue;
	struct ast_rtp_instance *rtp = NULL;
	struct ast_rtp_instance_stats stats;
	unsigned int framing;

	ast_channel_lock(chan);
	for (p = ast_channel_writetrans(chan); p; p = p->next) {
		if (p->t && p->t->newpvt == lintoopus_new) {
			opvt = p->pvt;
			break;
		}
	}
	if (!opvt || !opvt->enc) {
		goto done;
	}

	/* the peer's a=ptime (pjsip: only with use_ptime=yes), else the framing of the format */
	glue = ast_rtp_instance_get_glue(ast_channel_tech(chan)->type);
	if (glue && glue->get_rtp_info) {
		glue->get_rtp_info(chan, &rtp);
	}
	framing = rtp ? ast_rtp_codecs_get_framing(ast_rtp_instance_get_codecs(rtp)) : 0;
	if (!framing) {
		framing = ast_format_cap_get_format_framing(ast_channel_nativeformats(chan), ast_format_opus);
	}
	if (framing == 10 || framing == 20 || framing == 40 || framing == 60) {
		const int fs = opvt->sampling_rate * (int) framing / 1000;

		if (fs != opvt->framesize) {
			ast_debug(2, "Opus encoder #%d (%s): ptime %u ms\n", opvt->id, ast_channel_name(chan), framing);
			opvt->framesize = fs;
		}
	}

	if (!c->adaptive_fec || !rtp) {
		goto done;
	}
	memset(&stats, 0, sizeof(stats));
	if (!ast_rtp_instance_get_stats(rtp, &stats, AST_RTP_INSTANCE_STAT_ALL)) {
		if (!opvt->have_stats) {
			opvt->have_stats = 1;
			opvt->last_txcount = stats.txcount;
			opvt->last_txploss = stats.txploss;
		} else if (++opvt->have_stats > TUNE_WINDOW && stats.txcount - opvt->last_txcount >= 100) {
			const unsigned int sent = stats.txcount - opvt->last_txcount;
			const int lost = (int) (stats.txploss - opvt->last_txploss);
			const double pct = lost > 0 ? 100.0 * lost / sent : 0.0;
			int perc;

			/* 2026-12-01: more lost than sent is a broken receiver report (seen once from a VoLTE network:
			 * +41279 lost in one report, then 0 %): that window is ignored */
			if (lost > (int) sent) {
				ast_debug(1, "Opus encoder #%d (%s): implausible RTCP report (%d lost of %u sent), ignored\n",
					opvt->id, ast_channel_name(chan), lost, sent);
			} else {
				opvt->loss_avg = opvt->have_stats > TUNE_WINDOW + 1 ? (opvt->loss_avg + pct) / 2 : pct;
			}
			perc = MIN(50, MAX(opvt->loss_floor, (int) (opvt->loss_avg + 0.99)));
			if (perc != opvt->packet_loss) {
				opus_encoder_ctl(opvt->enc, OPUS_SET_PACKET_LOSS_PERC(perc));
				ast_debug(2, "Opus encoder #%d (%s): peer reports %.1f%% loss -> packet_loss %d%%\n",
					opvt->id, ast_channel_name(chan), pct, perc);
				opvt->packet_loss = perc;
				ast_atomic_fetchadd_int(&usage.loss_adapted, 1);
			}
			opvt->have_stats = 1;
			opvt->last_txcount = stats.txcount;
			opvt->last_txploss = stats.txploss;
		}
	}
done:
	ao2_cleanup(rtp);
	ast_channel_unlock(chan);
}

static void *tune_thread(void *data)
{
	ast_mutex_lock(&tune_lock);
	while (!tune_stop) {
		struct timeval tv = ast_tvadd(ast_tvnow(), ast_samp2tv(TUNE_INTERVAL_MS, 1000));
		struct timespec ts = { .tv_sec = tv.tv_sec, .tv_nsec = tv.tv_usec * 1000 };

		ast_cond_timedwait(&tune_cond, &tune_lock, &ts);
		if (tune_stop) {
			break;
		}
		if (usage.encoders > 0) {
			const struct opus_config c = config_get();
			struct ast_channel_iterator *it;
			struct ast_channel *chan;

			ast_mutex_unlock(&tune_lock);
			if ((it = ast_channel_iterator_all_new())) {
				while ((chan = ast_channel_iterator_next(it))) {
					tune_channel(chan, &c);
					ast_channel_unref(chan);
				}
				ast_channel_iterator_destroy(it);
			}
			ast_mutex_lock(&tune_lock);
		}
	}
	ast_mutex_unlock(&tune_lock);
	return NULL;
}

/* RTP: the number of samples of a packet (the core assumes 20 ms) */
static int opus_samples(struct ast_frame *frame)
{
	const int n = opus_packet_get_nb_samples(frame->data.ptr, frame->datalen, OPUS_RATE);

	return n > 0 ? n : 0;
}

/* ---- module ---- */

static int reload(void)
{
	config_load();
	format_attributes_set();
	return AST_MODULE_LOAD_SUCCESS;
}

static int unload_module(void)
{
	int i;

	for (i = 0; i < ARRAY_LEN(translators); i++) {
		ast_unregister_translator(translators[i]);
	}
	ast_cli_unregister_multiple(cli, ARRAY_LEN(cli));

	if (tune_thread_id != AST_PTHREADT_NULL) {
		ast_mutex_lock(&tune_lock);
		tune_stop = 1;
		ast_cond_signal(&tune_cond);
		ast_mutex_unlock(&tune_lock);
		pthread_join(tune_thread_id, NULL);
		tune_thread_id = AST_PTHREADT_NULL;
		ast_cond_destroy(&tune_cond);
	}

	if (opus_codec) {
		opus_codec->samples_count = opus_samples_previous;
		ao2_ref(opus_codec, -1);
		opus_codec = NULL;
	}
	if (opus_format_previous) {
		ast_format_cache_set(opus_format_previous);
		ao2_ref(opus_format_previous, -1);
		opus_format_previous = NULL;
	}
	return 0;
}

static int load_module(void)
{
	int i, res = 0;

	opus_codec = ast_codec_get("opus", AST_MEDIA_TYPE_AUDIO, OPUS_RATE);
	if (!opus_codec) {
		ast_log(LOG_ERROR, "The codec opus is not registered\n");
		return AST_MODULE_LOAD_DECLINE;
	}
	opus_samples_previous = opus_codec->samples_count;
	opus_codec->samples_count = opus_samples;

	opus_format_previous = ast_format_cache_get("opus");
	config_load();
	format_attributes_set();

	for (i = 0; i < ARRAY_LEN(translators); i++) {
		res |= ast_register_translator(translators[i]);
	}
	ast_cli_register_multiple(cli, ARRAY_LEN(cli));
	tune_stop = 0;
	ast_cond_init(&tune_cond, NULL);
	if (!res && ast_pthread_create_background(&tune_thread_id, NULL, tune_thread, NULL)) {
		ast_log(LOG_WARNING, "Opus: no thread for adaptive FEC/ptime\n");
		tune_thread_id = AST_PTHREADT_NULL;
		ast_cond_destroy(&tune_cond);
	}
	if (res) {
		unload_module();
		return AST_MODULE_LOAD_DECLINE;
	}
	return AST_MODULE_LOAD_SUCCESS;
}

AST_MODULE_INFO(ASTERISK_GPL_KEY, AST_MODFLAG_LOAD_ORDER, "Opus Coder/Decoder (libopus)",
	.support_level = AST_MODULE_SUPPORT_EXTENDED,
	.load = load_module,
	.unload = unload_module,
	.reload = reload,
	/* after res_format_attr_opus, before res_pjsip (endpoints take the cached format with its attributes) */
	.load_pri = AST_MODPRI_CHANNEL_DEPEND - 10,
	.requires = "res_format_attr_opus",
);
