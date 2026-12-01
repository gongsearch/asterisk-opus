# Opus for Asterisk 24 (open source, libopus 1.6)

**Open-source Opus transcoding for Asterisk 24 with libopus 1.5/1.6 – a replacement for the closed binary
`codec_opus`: loss recovery from in-band FEC and Deep REDundancy (DRED), neural packet loss concealment, FEC adapted
to the loss the peer reports via RTCP, comfort noise in DTX pauses and `codecs.conf` compatible with the binary
module.**

> This repository (branch `asterisk-24`) is based on the work of **Alexander Traud**,
> [traud/asterisk-opus](https://github.com/traud/asterisk-opus) (itself based on the code of Lorenzo Miniero and
> Sean Bright) – ported to Asterisk 24 and libopus 1.5/1.6, and extended. Like the original it is licensed under the
> **GNU General Public License version 2** ([LICENSE](LICENSE)). Tested with Asterisk 24.0.0 (Debian 13, x86_64)
> and libopus 1.6.1 (built statically with DRED, deep PLC and OSCE) as well as Debian's libopus 1.5.2.

The binary `codec_opus` of Sangoma/Digium contains libopus 1.2.1 (2017), does not conceal lost packets without a
jitter buffer and sends usage statistics to stats.asterisk.org. Asterisk itself supports Opus pass-through and
negotiates its SDP parameters (`res_format_attr_opus`); this module adds the transcoding.

## Part of a set

Five repositories for Asterisk 24 that are used together on a production system (VoLTE and SIP trunks, DECT
phones, softphones). Each one also works on its own; [asterisk-hd-voice](https://github.com/gongsearch/asterisk-hd-voice)
builds, tests and installs all of them with one script.

[![build](https://github.com/gongsearch/asterisk-opus/actions/workflows/build.yml/badge.svg)](https://github.com/gongsearch/asterisk-opus/actions/workflows/build.yml)
(every push: Asterisk 24.0.0 with the whole set built and tested)

| Repository | What it adds |
|---|---|
| [asterisk-amr](https://github.com/gongsearch/asterisk-amr) (branch `asterisk-24`) | AMR and AMR-WB: transcoding and pass-through, the complete RFC 4867 payload format, redundancy and CMR rate adaptation |
| [asterisk-evs](https://github.com/gongsearch/asterisk-evs) (branch `asterisk-24`) | 3GPP EVS (the VoLTE codec): transcoding and pass-through, channel-aware mode, CMR, EVS AMR-WB IO <-> AMR-WB |
| **asterisk-opus** (this repository) (branch `asterisk-24`) | open-source Opus transcoding with libopus 1.6: FEC, DRED, deep PLC, FEC adapted to the reported loss |
| [asterisk-plc](https://github.com/gongsearch/asterisk-plc) | packet loss concealment for G.711 and G.722 |
| [asterisk-codec-align](https://github.com/gongsearch/asterisk-codec-align) | re-INVITEs bridged call legs to a common codec, so Asterisk does not transcode; comfort noise for DTX legs, RTCP quality samples |
| [asterisk-hd-voice](https://github.com/gongsearch/asterisk-hd-voice) | `compile.sh`: builds, tests and installs Asterisk 24 with all five |

**Packet loss across the set:** every decoder conceals lost packets itself (no jitter buffer needed), so
Asterisk's `genericplc` can stay off.

| Codec | Recovery and concealment |
|---|---|
| Opus | in-band FEC of the next packet, then Deep REDundancy (DRED, up to 1 s from later packets), then the neural deep PLC of libopus; the FEC strength follows the loss the peer reports via RTCP |
| EVS | redundant frames (switched on by the reported loss; partial copies of a peer's channel-aware mode are used), then the concealment of the 3GPP decoder; comfort noise in DTX pauses |
| AMR, AMR-WB | redundant frames (RFC 4867, switched on by the reported loss), then the concealment of the OpenCORE decoder; CMR asks the peer for a lower bit rate (against congestion) |
| G.711, G.722 | waveform substitution in the spirit of ITU-T G.711 Appendix I, at 8 and 16 kHz |

Which protection pays off at which loss was measured with ViSQOL: [measured speech quality](https://github.com/gongsearch/asterisk-hd-voice#measured-speech-quality).

## What this repository contains

| File | Purpose |
|---|---|
| `codecs/codec_opus_open_source.c` | the transcoding module (Opus <-> signed linear 8/12/16/24/48 kHz) |
| `codecs/ex_opus.h` | a sample frame for Asterisk's translation cost calculation |
| `tests/opus_pkts.c` | encodes PCM into Opus test streams (FEC, DTX, DRED) |
| `tests/opus_ana.py`, `tests/opus_toc.py` | analysis of test calls (loss recovery, packet durations) |

## Features

* **Asterisk 24.** Format attributes are read through `ast_format_attribute_get()` of Asterisk's
  `res_format_attr_opus`. The original copied a private struct of that module whose layout no longer
  matches (it read the wrong fields). The format modules (Ogg Opus, VP8), the attribute module and
  `opus.h` of the original are gone: Asterisk has its own.
* **`codecs.conf`** with the options of the binary module, so an existing `[opus]` section keeps
  working, plus the options of this module (see below). `module reload codec_opus_open_source.so`
  re-reads it for new calls.
* **Our SDP.** The options go into the cached format `opus`, so Asterisk advertises them
  (`useinbandfec=1`, `usedtx=1`, `maxplaybackrate`, `maxaveragebitrate` for a fixed `bitrate`), like the
  binary module. The module loads before `res_pjsip` for that. Endpoints keep the format they were
  created with: after reloading this module, they get the new attributes only with a restart or a
  `pjsip reload` of a changed `pjsip.conf`. Asterisk's negotiation then enables FEC only if both sides
  want it, DTX and CBR if one side asks for it, and takes the lower `maxplaybackrate`/`maxaveragebitrate`.
* **Encoder:** always mono (Asterisk's signed linear is mono; with `stereo=1` the original created a
  two-channel encoder and fed it mono samples). Bandwidth limited by the input rate, `max_bandwidth`,
  `max_playback_rate` and the peer's `maxplaybackrate`; bitrate by `bitrate` and the peer's
  `maxaveragebitrate`. DTX packets (1-2 bytes) are not sent.
* **Adaptive FEC (`adaptive_fec`):** (measured with ViSQOL, 24 kbit/s wideband: FEC costs nothing at low loss – MOS
  4.40 vs 4.44 at 0 % – and gives 4.32/4.01 instead of 4.20/3.80 at 10/20 % random loss,
  [measurements](https://github.com/gongsearch/asterisk-hd-voice#measured-speech-quality)) a thread looks at the channels whose write path ends in an Opus
  encoder every 2 s and sets the encoder's expected packet loss from the loss the peer reports in its
  RTCP receiver reports (10 s windows, smoothed), at least `packet_loss`, at most 50 %. libopus then
  spends more or less on FEC, and on DRED when `dred_duration` is set (DRED needs about 20 % loss and
  a high enough bitrate, otherwise libopus sends none).
* **ptime:** the same thread sets the encoder's frame size (10, 20, 40 or 60 ms) from the peer's
  `a=ptime` (pjsip applies it only with `use_ptime=yes` on the endpoint) or the endpoint's framing; the
  first up to 2 s of a call are 20 ms.
* **Loss detection in the decoder,** from the RTP sequence number and timestamp (the same logic as
  [asterisk-plc](https://github.com/gongsearch/asterisk-plc)); the original needed an experimental
  patch of `main/translate.c` for this. For the frames lost before a packet, in the order of libopus'
  `opus_demo`:
  * the frame right before the packet from its in-band FEC (LBRR);
  * older ones from its **Deep REDundancy (DRED)** (libopus 1.5+ built with `--enable-dred`; the sender
    must send DRED);
  * the rest concealed: with `decoder_complexity` >= 5 the neural *deep PLC* (>= 6/7 also enhance the
    decoded speech with LACE/NoLACE), if libopus was built with it;
  * gaps longer than `max_conceal_ms` are an outage and not filled; duplicates and late packets are
    dropped.
* **Behind a jitter buffer (`jb_lookahead`):** a jitter buffer reports a lost packet as an interpolated
  frame when the slot is due - before the next packet with the FEC for it has been passed on. With the
  first interpolated frame the decoder therefore switches to one frame look-ahead: it holds one packet
  back, and an interpolated slot is recovered from the FEC of the next packet instead of concealed
  (20 ms more delay, once per call). Interpolated frames of `JITTERBUFFER()` are concealed otherwise
  (`native_plc`); after a DTX packet that gives Opus comfort noise. A timestamp jump *without* a
  sequence gap (DTX) is not filled when the next packet arrives, because that audio would be late;
  pauses are filled only with a jitter buffer (e.g. `res_codec_align` sets one when it keeps
  transcoding).
* **Bandwidth extension (`bwe`):** libopus 1.6 extends wideband speech to fullband - only for decoders
  to 48 kHz (not for G.722/G.711 legs).
* `opus show`: libopus version, configuration and counters (lost frames from FEC/DRED/concealed,
  interpolated frames, dropped packets, loss adaptations).

## Measurements

Opus caller (32 kbit/s, wideband, FEC for 10 % loss) -> Asterisk -> G.722 callee, 12 s of speech; SNR
against the lossless call:

| | binary `codec_opus` | this module |
|---|---|---|
| every 10th packet lost, no jitter buffer | lost packets missing (-120 ms) | filled; lost slots 36.7 dB (FEC) |
| every 4th packet lost, no jitter buffer | lost packets missing (-380 ms) | filled; lost slots 27.2 dB |
| every 10th lost, fixed jitter buffer 60 ms | - | lost slots 28.8 dB with look-ahead (13.0 dB without) |
| every 4th lost, fixed jitter buffer 60 ms | - | per second 18.2 dB with look-ahead (5.6 dB without) |
| DTX (2 s pauses), jitter buffer | - | stream continuous, comfort noise |

Bursts of 3 lost packets every 10 (48 kbit/s, FEC + DRED for 20 % loss): with DRED the log-spectral
distance per second falls from 6.16 to 5.88 dB; DRED resynthesises speech, so the waveform SNR does not
show it.

## Installing

Needs libopus 1.5 or newer for DRED and deep PLC (`libopus-dev`; older versions work without them).
For libopus 1.6 on a distribution that has 1.5 (Debian 13), build it statically into the module:

	wget https://downloads.xiph.org/releases/opus/opus-1.6.1.tar.gz   # check SHA256SUMS.txt
	tar xzf opus-1.6.1.tar.gz && cd opus-1.6.1
	./configure --prefix=/opt/opus-1.6.1 --disable-shared --with-pic --enable-dred --enable-deep-plc \
		--enable-osce --disable-doc --disable-extra-programs
	make && sudo make install

In the Asterisk source tree:

	cp ./asterisk-opus/codecs/codec_opus_open_source.c ./asterisk-opus/codecs/ex_opus.h ./codecs/
	./bootstrap.sh && ./configure
	# only with the static libopus: (the symbols stay inside the module)
	sed -i 's|^OPUS_INCLUDE=.*|OPUS_INCLUDE=-I/opt/opus-1.6.1/include|; s|^OPUS_LIB=.*|OPUS_LIB=/opt/opus-1.6.1/lib/libopus.a -lm -Wl,--exclude-libs,ALL|' makeopts
	make menuselect.makeopts
	./menuselect/menuselect --enable codec_opus_open_source menuselect.makeopts
	make && sudo make install

Do not load the binary `codec_opus` at the same time (`noload => codec_opus.so`).

Example `codecs.conf`:

	[opus]
	type=opus
	packet_loss=10        ; expected loss in percent (minimum with adaptive_fec)
	complexity=10
	max_bandwidth=full
	signal=voice
	application=voip
	max_playback_rate=48000
	cbr=no
	fec=yes               ; advertise useinbandfec=1 and send FEC (if the peer wants it too)
	dtx=yes               ; advertise usedtx=1
	; options of this module (defaults):
	adaptive_fec=yes      ; packet_loss from the peer's RTCP reports, ptime from a=ptime
	dred_duration=0       ; encoder DRED in 10 ms frames (0-100), e.g. 10; only for peers that decode DRED
	dred=yes              ; decoder: recover lost frames from the DRED of the next packet
	decoder_complexity=10 ; libopus 1.5+: deep PLC (>= 5), LACE (6), NoLACE (7+)
	jb_lookahead=yes      ; behind a jitter buffer: one frame look-ahead for FEC/DRED
	max_conceal_ms=100    ; longest gap filled when the next packet arrives (0-1000)
	bwe=yes               ; decoders to 48 kHz: bandwidth extension (libopus 1.6)

## Tests

* `tests/opus_pkts.c` encodes 48 kHz PCM into the packet files of
  [asterisk-amr](https://github.com/gongsearch/asterisk-amr)'s `tests/sip_amr_test.py` (variants `opus`,
  `opusdtx`), with FEC, DTX and DRED. Build it against a libopus with DRED (the one of the module).
* `tests/opus_ana.py` compares recordings of test calls Opus caller -> Asterisk -> G.722 callee with
  packet loss (`sip_amr_test.py`: drop every n-th packet, `AMR_TEST_BURST` for bursts): length, SNR,
  SNR in the lost slots, per second locally aligned SNR and log-spectral distance.
* `tests/opus_toc.py` shows the packet durations of a recording (`AMR_TEST_RX`), e.g. for ptime.
* `sip_amr_test.py` also sends RTCP receiver reports with a claimed loss (`AMR_TEST_RR_LOSS`) for
  `adaptive_fec`, and offers another `a=ptime` (`AMR_TEST_SDP_PTIME`).

## Credits and license

* **Alexander Traud** maintained the open-source module for Asterisk 13 to 15
  ([traud/asterisk-opus](https://github.com/traud/asterisk-opus)); this repository is based on that work.
* [Lorenzo Miniero](https://github.com/meetecho/asterisk-opus) created the original code for Asterisk 11.
* [Sean Bright](https://github.com/seanbright/asterisk-opus) ported the transcoding code to Asterisk 13.
* [Tzafrir Cohen](https://issues.asterisk.org/jira/browse/ASTERISK-21981) drove the pass-through support for Asterisk 13.
* The [Opus team](https://opus-codec.org/contact/) for libopus.

Licensed under the GNU General Public License version 2 like the original, see [LICENSE](LICENSE). libopus is
BSD-licensed.
