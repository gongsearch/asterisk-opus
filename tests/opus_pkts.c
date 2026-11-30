/*
 * opus_pkts - encode 48 kHz mono s16le PCM (stdin) into Opus packets (stdout) in the packet-file
 * format of asterisk-amr/tests/sip_amr_test.py: per 20 ms frame ">HI" (payload length, frame index)
 * followed by the payload. With DTX, the 1-2 byte packets of silent frames are left out (a sender
 * does not transmit them), so the frame index jumps: in RTP that is a timestamp jump without a
 * sequence-number gap.
 *
 *   opus_pkts <bitrate> <fec-loss-percent> <dtx 0|1> [bandwidth nb|wb|swb|fb [dred-10ms-frames]] <in.raw >out.bin
 *
 *   cc -O2 -o opus_pkts opus_pkts.c $(pkg-config --cflags --libs opus)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <opus.h>

int main(int argc, char **argv)
{
	int bitrate, loss, dtx, err, bw = OPUS_BANDWIDTH_FULLBAND, dred = 0;
	unsigned int idx = 0, sent = 0, skipped = 0;
	opus_int16 pcm[960];
	unsigned char pkt[1500];
	OpusEncoder *enc;

	if (argc < 4) {
		fprintf(stderr, "usage: %s <bitrate> <fec-loss-percent> <dtx 0|1> [nb|wb|swb|fb] <in >out\n", argv[0]);
		return 1;
	}
	bitrate = atoi(argv[1]);
	loss = atoi(argv[2]);
	dtx = atoi(argv[3]);
	if (argc > 4) {
		bw = !strcmp(argv[4], "nb") ? OPUS_BANDWIDTH_NARROWBAND : !strcmp(argv[4], "wb") ? OPUS_BANDWIDTH_WIDEBAND
			: !strcmp(argv[4], "swb") ? OPUS_BANDWIDTH_SUPERWIDEBAND : OPUS_BANDWIDTH_FULLBAND;
	}
	if (argc > 5) {
		dred = atoi(argv[5]);
	}
	enc = opus_encoder_create(48000, 1, OPUS_APPLICATION_VOIP, &err);
	if (err != OPUS_OK) {
		fprintf(stderr, "opus_encoder_create: %s\n", opus_strerror(err));
		return 1;
	}
	opus_encoder_ctl(enc, OPUS_SET_BITRATE(bitrate));
	opus_encoder_ctl(enc, OPUS_SET_MAX_BANDWIDTH(bw));
	opus_encoder_ctl(enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
	opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(loss > 0));
	opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(loss));
	opus_encoder_ctl(enc, OPUS_SET_DTX(dtx));
	opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(10));
	if (dred > 0) {
#ifdef OPUS_SET_DRED_DURATION_REQUEST
		err = opus_encoder_ctl(enc, OPUS_SET_DRED_DURATION(dred));
		if (err != OPUS_OK) {
			fprintf(stderr, "DRED: %s\n", opus_strerror(err));
			return 1;
		}
#else
		fprintf(stderr, "DRED needs libopus 1.5 or newer\n");
		return 1;
#endif
	}

	while (fread(pcm, sizeof(pcm[0]), 960, stdin) == 960) {
		int n = opus_encode(enc, pcm, 960, pkt, sizeof(pkt));

		if (n < 0) {
			fprintf(stderr, "opus_encode: %s\n", opus_strerror(n));
			return 1;
		}
		if (dtx && n <= 2) {
			skipped++;
		} else {
			unsigned char h[6] = { n >> 8, n, idx >> 24, idx >> 16, idx >> 8, idx };

			fwrite(h, 1, 6, stdout);
			fwrite(pkt, 1, n, stdout);
			sent++;
		}
		idx++;
	}
	fprintf(stderr, "%u frames, %u packets, %u DTX frames not sent%s\n", idx, sent, skipped, dred ? ", with DRED" : "");
	opus_encoder_destroy(enc);
	return 0;
}
