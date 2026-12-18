# DekTec's input and output device on CDTAPI's emulated DTA-2178, which receives SDI
# from a file and sends it to one, so that no card is needed. The output tests take
# the md5 of what the port sent, which ends in the black frame the channel sends after
# the last, with the payload ID of its standard; the input tests make a file of frames
# with the sdi muxer and take the framemd5 of what the port receives.

DEKTEC_VF_P = scale,format=yuv422p10le
DEKTEC_VF_I = setfield=tff,scale,format=yuv422p10le

# A source of $(4) seconds: testsrc of size $(1) at $(2) frames per second through the
# video filters $(3), and a sine.
DEKTEC_SRC_T = -f lavfi -i testsrc=s=$(1):r=$(2) -f lavfi -i sine=r=48000 -t $(4) \
               -vf $(3) -af aresample,aformat=sample_fmts=s32 -c:a pcm_s24le \
               -flags +bitexact -fflags +bitexact

# The same, of 0.4 seconds. A 2160p frame is 25 MB, so the 4K cases take 0.1 seconds.
DEKTEC_SRC = $(call DEKTEC_SRC_T,$(1),$(2),$(3),0.4)
DEKTEC_SRC_4K = $(call DEKTEC_SRC_T,$(1),$(2),$(3),0.1)

# A still source for the 4K input tests: SMPTE bars of size $(1) at $(2) frames per
# second, and a 750 Hz sine, which makes whole periods in a frame at 30 and 50 frames
# per second. Every frame is the same, so that the test holds when the emulated port
# drops frames, as it may while ffmpeg sets up its output: a 2160p frame fills much of
# the port's buffer.
DEKTEC_SRC_STILL_4K = -f lavfi -i smptehdbars=s=$(1):r=$(2) -f lavfi -i sine=r=48000:f=750 \
                      -t 0.1 -vf $(3) -af aresample,aformat=sample_fmts=s32 \
                      -c:a pcm_s24le -flags +bitexact -fflags +bitexact

FATE_DEKTEC_OUT += fate-dektec-sdi-out-576i50
fate-dektec-sdi-out-576i50: CMD = dektec_sdi_out 3 $(call DEKTEC_SRC,720x576,25,$(DEKTEC_VF_I))
fate-dektec-sdi-out-576i50: CMP = oneline
fate-dektec-sdi-out-576i50: REF = 34fb4744b9328eb46149c732e9b2a908

FATE_DEKTEC_OUT += fate-dektec-sdi-out-720p50
fate-dektec-sdi-out-720p50: CMD = dektec_sdi_out 3 $(call DEKTEC_SRC,1280x720,50,$(DEKTEC_VF_P))
fate-dektec-sdi-out-720p50: CMP = oneline
fate-dektec-sdi-out-720p50: REF = 05cd7507550a9919335a39b7f26522ef

FATE_DEKTEC_OUT += fate-dektec-sdi-out-1080i50
fate-dektec-sdi-out-1080i50: CMD = dektec_sdi_out 3 $(call DEKTEC_SRC,1920x1080,25,$(DEKTEC_VF_I))
fate-dektec-sdi-out-1080i50: CMP = oneline
fate-dektec-sdi-out-1080i50: REF = bfc6105a43bcb9de524020f17ba22b54

# 2160p over one link, on ports 1 and 5, which are the 12G ports of the emulated card:
# 2160p30 is carried on one 6G link and 2160p50 on one 12G link (0014).
FATE_DEKTEC_OUT += fate-dektec-sdi-out-2160p30
fate-dektec-sdi-out-2160p30: CMD = dektec_sdi_out 5 $(call DEKTEC_SRC_4K,3840x2160,30,$(DEKTEC_VF_P))
fate-dektec-sdi-out-2160p30: CMP = oneline
fate-dektec-sdi-out-2160p30: REF = f5332c3d49f668a4148dbbd8838f0a5a

FATE_DEKTEC_OUT += fate-dektec-sdi-out-2160p50
fate-dektec-sdi-out-2160p50: CMD = dektec_sdi_out 5 $(call DEKTEC_SRC_4K,3840x2160,50,$(DEKTEC_VF_P))
fate-dektec-sdi-out-2160p50: CMP = oneline
fate-dektec-sdi-out-2160p50: REF = 9fde2bb7c38a51e519eb8ac7b00fe77d

# 1080i59.94, a rate whose frame does not last a whole number of microseconds, and whose
# audio follows a cadence of five frames: sent from a source, and copied from an .sdi
# file with -c copy, which must send the same.
FATE_DEKTEC_OUT += fate-dektec-sdi-out-1080i59_94
fate-dektec-sdi-out-1080i59_94: CMD = dektec_sdi_out 3 $(call DEKTEC_SRC,1920x1080,30000/1001,$(DEKTEC_VF_I))
fate-dektec-sdi-out-1080i59_94: CMP = oneline
fate-dektec-sdi-out-1080i59_94: REF = 1c2d750582d229e8ea91cff4ef24f322

FATE_DEKTEC_COPY += fate-dektec-sdi-copy-out-1080i59_94
fate-dektec-sdi-copy-out-1080i59_94: CMD = dektec_sdi_copy_out 3 $(call DEKTEC_SRC,1920x1080,30000/1001,$(DEKTEC_VF_I))
fate-dektec-sdi-copy-out-1080i59_94: CMP = oneline
fate-dektec-sdi-copy-out-1080i59_94: REF = 1c2d750582d229e8ea91cff4ef24f322

# 2160p50 copied from an .sdi file over 12G, which must send what the source sent.
FATE_DEKTEC_COPY += fate-dektec-sdi-copy-out-2160p50
fate-dektec-sdi-copy-out-2160p50: CMD = dektec_sdi_copy_out 5 $(call DEKTEC_SRC_4K,3840x2160,50,$(DEKTEC_VF_P))
fate-dektec-sdi-copy-out-2160p50: CMP = oneline
fate-dektec-sdi-copy-out-2160p50: REF = 9fde2bb7c38a51e519eb8ac7b00fe77d

FATE_DEKTEC_IN += fate-dektec-sdi-in-576i50
fate-dektec-sdi-in-576i50: CMD = dektec_sdi_in 625I50 10 $(call DEKTEC_SRC,720x576,25,$(DEKTEC_VF_I))

FATE_DEKTEC_IN += fate-dektec-sdi-in-720p50
fate-dektec-sdi-in-720p50: CMD = dektec_sdi_in 720P50 20 $(call DEKTEC_SRC,1280x720,50,$(DEKTEC_VF_P))

FATE_DEKTEC_IN += fate-dektec-sdi-in-1080i50
fate-dektec-sdi-in-1080i50: CMD = dektec_sdi_in 1080I50 10 $(call DEKTEC_SRC,1920x1080,25,$(DEKTEC_VF_I))

# The same from v210 packets, which must send what the frames sent.
FATE_DEKTEC_V210 += fate-dektec-sdi-out-v210-1080i59_94
fate-dektec-sdi-out-v210-1080i59_94: CMD = dektec_sdi_out 3 $(call DEKTEC_SRC,1920x1080,30000/1001,$(DEKTEC_VF_I)) -c:v v210
fate-dektec-sdi-out-v210-1080i59_94: CMP = oneline
fate-dektec-sdi-out-v210-1080i59_94: REF = 1c2d750582d229e8ea91cff4ef24f322

FATE_DEKTEC_IN += fate-dektec-sdi-in-1080i59_94
fate-dektec-sdi-in-1080i59_94: CMD = dektec_sdi_in 1080I59_94 10 $(call DEKTEC_SRC,1920x1080,30000/1001,$(DEKTEC_VF_I))

# The input's video as v210 packets, which decode to the images of
# fate-dektec-sdi-in-1080i59_94.
FATE_DEKTEC_V210 += fate-dektec-sdi-in-v210-1080i59_94
fate-dektec-sdi-in-v210-1080i59_94: CMD = dektec_sdi_in_v210 1080I59_94 10 $(call DEKTEC_SRC,1920x1080,30000/1001,$(DEKTEC_VF_I))

FATE_DEKTEC_IN += fate-dektec-sdi-in-2160p30
fate-dektec-sdi-in-2160p30: CMD = dektec_sdi_in 2160P30 3 $(call DEKTEC_SRC_STILL_4K,3840x2160,30,$(DEKTEC_VF_P))

FATE_DEKTEC_IN += fate-dektec-sdi-in-2160p50
fate-dektec-sdi-in-2160p50: CMD = dektec_sdi_in 2160P50 5 $(call DEKTEC_SRC_STILL_4K,3840x2160,50,$(DEKTEC_VF_P))

# 3G level B, sent as the card holds it, a picture of level A at a time with the field
# the channel sets: from a source and copied from an .sdi file, which must send the
# same. The emulated card's sink and source hold frames of the interface, as an .sdi
# file does: the sink starts with the card's first picture, of field 2, and a black
# field 1. The input receives what the output sent, at the pace of its reads, and
# places each picture by its field.
FATE_DEKTEC_OUT += fate-dektec-sdi-out-1080p50b
fate-dektec-sdi-out-1080p50b: CMD = dektec_sdi_out 3 $(call DEKTEC_SRC,1920x1080,50,$(DEKTEC_VF_P)) -sdi_standard 3GB1080p50
fate-dektec-sdi-out-1080p50b: CMP = oneline
fate-dektec-sdi-out-1080p50b: REF = fa57d16d93d3227e90968b251c561b1b

FATE_DEKTEC_OUT += fate-dektec-sdi-out-1080p59_94b
fate-dektec-sdi-out-1080p59_94b: CMD = dektec_sdi_out 3 $(call DEKTEC_SRC,1920x1080,60000/1001,$(DEKTEC_VF_P)) -sdi_standard 3GB1080p59_94
fate-dektec-sdi-out-1080p59_94b: CMP = oneline
fate-dektec-sdi-out-1080p59_94b: REF = 0986d3d43227d30f6e75efda6a0e9800

FATE_DEKTEC_COPY += fate-dektec-sdi-copy-out-1080p59_94b
fate-dektec-sdi-copy-out-1080p59_94b: CMD = dektec_sdi_copy_out_std 3 3GB1080p59_94 $(call DEKTEC_SRC,1920x1080,60000/1001,$(DEKTEC_VF_P))
fate-dektec-sdi-copy-out-1080p59_94b: CMP = oneline
fate-dektec-sdi-copy-out-1080p59_94b: REF = 0986d3d43227d30f6e75efda6a0e9800

FATE_DEKTEC_LOOP += fate-dektec-sdi-in-1080p50b
fate-dektec-sdi-in-1080p50b: CMD = dektec_sdi_loop 1080P50B 3GB1080p50 10 $(call DEKTEC_SRC,1920x1080,50,$(DEKTEC_VF_P))

FATE_DEKTEC_LOOP += fate-dektec-sdi-in-1080p59_94b
fate-dektec-sdi-in-1080p59_94b: CMD = dektec_sdi_loop 1080P59_94B 3GB1080p59_94 10 $(call DEKTEC_SRC,1920x1080,60000/1001,$(DEKTEC_VF_P))

# The colour of each frame goes out through port 3 in the payload ID, and the input on
# port 1 reads it back, the stream's from the payload ID it detected (CDTAPI's plan
# 0043): HLG and BT.2020 in 1080i50, and PQ in full range in 1080p50 on 3G level A. Not
# 3G level B: the emulated sink completes the lone field 2 the output starts with by a
# black field 1 of its own, with the standard's default signalling, which the input
# then reads first.
DEKTEC_COLOUR_HLG = setparams=color_trc=arib-std-b67:color_primaries=bt2020:colorspace=bt2020nc
DEKTEC_COLOUR_PQ = setparams=color_trc=smpte2084:color_primaries=bt2020:colorspace=bt2020nc:range=pc
DEKTEC_COLOUR_VF_HLG = setfield=tff,$(DEKTEC_COLOUR_HLG),scale,format=yuv422p10le
DEKTEC_COLOUR_VF_PQ = $(DEKTEC_COLOUR_PQ),scale,format=yuv422p10le

FATE_DEKTEC_COLOUR += fate-dektec-sdi-colour-hlg-1080i50
fate-dektec-sdi-colour-hlg-1080i50: CMD = dektec_sdi_colour 1080I50 HD1080i $(call DEKTEC_SRC,1920x1080,25,$(DEKTEC_COLOUR_VF_HLG))

FATE_DEKTEC_COLOUR += fate-dektec-sdi-colour-pq-1080p50
fate-dektec-sdi-colour-pq-1080p50: CMD = dektec_sdi_colour 1080P50 3GA1080p $(call DEKTEC_SRC,1920x1080,50,$(DEKTEC_COLOUR_VF_PQ))

# The sink of a level-B output read with the sdi demuxer, and a file of the sdi muxer
# received on an input: the frames of the interface are the same on both sides.
FATE_DEKTEC_DEMUX += fate-dektec-sdi-out-demux-1080p50b
fate-dektec-sdi-out-demux-1080p50b: CMD = dektec_sdi_out_demux 3 3GB1080p50 $(call DEKTEC_SRC,1920x1080,50,$(DEKTEC_VF_P))

FATE_DEKTEC_IN += fate-dektec-sdi-in-file-1080p50b
fate-dektec-sdi-in-file-1080p50b: CMD = dektec_sdi_in_std 1080P50B 3GB1080p50 10 - $(call DEKTEC_SRC,1920x1080,50,$(DEKTEC_VF_P))

FATE_DEKTEC_IN += fate-dektec-sdi-in-file-1080p59_94b
fate-dektec-sdi-in-file-1080p59_94b: CMD = dektec_sdi_in_std 1080P59_94B 3GB1080p59_94 10 - $(call DEKTEC_SRC,1920x1080,60000/1001,$(DEKTEC_VF_P))

# The same with a picture lost after the fourth: the pictures after it come one place
# on, their timestamps and their audio's with them.
FATE_DEKTEC_IN += fate-dektec-sdi-in-lost-1080p50b
fate-dektec-sdi-in-lost-1080p50b: CMD = dektec_sdi_in_std 1080P50B 3GB1080p50 10 4 $(call DEKTEC_SRC,1920x1080,50,$(DEKTEC_VF_P))

# An output that runs out of frames after ten starts again and sends the rest
# (0038, decision 3).
FATE_DEKTEC_OUT += fate-dektec-sdi-out-underflow-720p50
fate-dektec-sdi-out-underflow-720p50: CMD = dektec_sdi_out_starve 3 10 $(call DEKTEC_SRC_T,1280x720,50,$(DEKTEC_VF_P),1)
fate-dektec-sdi-out-underflow-720p50: CMP = oneline
fate-dektec-sdi-out-underflow-720p50: REF = started again after an underflow

# The ancillary packets of an ST 2038 stream go out with the video and the audio, through
# the emulated card into its input, which gives them back as an ST 2038 stream
DEKTEC_2038_API = $(APITESTSDIR)/api-smpte2038-test$(EXESUF)

FATE_DEKTEC_2038 += fate-dektec-sdi-smpte2038-1080i50
fate-dektec-sdi-smpte2038-1080i50: CMD = dektec_sdi_smpte2038 $(DEKTEC_2038_API) 1080I50 HD1080i hd 25 1 $(call DEKTEC_SRC,1920x1080,25,$(DEKTEC_VF_I))

$(FATE_DEKTEC_2038): $(DEKTEC_2038_API)
$(FATE_DEKTEC_2038): CMP = diff

DEKTEC_SRC_DEPS = LAVFI_INDEV TESTSRC_FILTER SMPTEHDBARS_FILTER SINE_FILTER \
                  SETFIELD_FILTER SCALE_FILTER FORMAT_FILTER ARESAMPLE_FILTER AFORMAT_FILTER \
                  WRAPPED_AVFRAME_ENCODER PCM_S24LE_ENCODER

FATE_DEKTEC-$(call ALLYES, DEKTEC_OUTDEV $(DEKTEC_SRC_DEPS)) += $(FATE_DEKTEC_OUT)
FATE_DEKTEC-$(call ALLYES, DEKTEC_INDEV SDI_MUXER FRAMEMD5_MUXER $(DEKTEC_SRC_DEPS)) += $(FATE_DEKTEC_IN)
FATE_DEKTEC-$(call ALLYES, DEKTEC_OUTDEV SDI_MUXER SDI_DEMUXER $(DEKTEC_SRC_DEPS)) += $(FATE_DEKTEC_COPY)
FATE_DEKTEC-$(call ALLYES, DEKTEC_OUTDEV SDI_DEMUXER FRAMEMD5_MUXER $(DEKTEC_SRC_DEPS)) += $(FATE_DEKTEC_DEMUX)
FATE_DEKTEC-$(call ALLYES, DEKTEC_INDEV DEKTEC_OUTDEV FRAMEMD5_MUXER $(DEKTEC_SRC_DEPS)) += $(FATE_DEKTEC_LOOP)
FATE_DEKTEC-$(call ALLYES, DEKTEC_INDEV DEKTEC_OUTDEV MPEGTS_MUXER MPEGTS_DEMUXER \
                           $(DEKTEC_SRC_DEPS)) += $(FATE_DEKTEC_2038)
FATE_DEKTEC-$(call ALLYES, DEKTEC_INDEV DEKTEC_OUTDEV SETPARAMS_FILTER FFPROBE \
                           $(DEKTEC_SRC_DEPS)) += $(FATE_DEKTEC_COLOUR)
FATE_DEKTEC-$(call ALLYES, DEKTEC_INDEV DEKTEC_OUTDEV SDI_MUXER FRAMEMD5_MUXER V210_ENCODER V210_DECODER \
                           $(DEKTEC_SRC_DEPS)) += $(FATE_DEKTEC_V210)

# With the realtime option on, as it is by default, a thread of the output sends on the
# card's clock: the card starts with black frames, and each frame of a source that is
# read at its own rate goes out at its time. The test is in SD, which the emulated card
# sends in real time on most machines; it asks for half of the source's 50 frames.
FATE_DEKTEC_OUT += fate-dektec-sdi-out-realtime-576i50
fate-dektec-sdi-out-realtime-576i50: CMD = dektec_sdi_out_realtime 3 25 -re -readrate_initial_burst 0.001 -f lavfi -i testsrc=s=720x576:r=25 -re -readrate_initial_burst 0.001 -f lavfi -i sine=r=48000 -t 2 -vf $(DEKTEC_VF_I) -af aresample,aformat=sample_fmts=s32 -c:a pcm_s24le -flags +bitexact -fflags +bitexact
fate-dektec-sdi-out-realtime-576i50: CMP = oneline
fate-dektec-sdi-out-realtime-576i50: REF = sent on the clock of the card

FATE_FFMPEG += $(FATE_DEKTEC-yes)
fate-dektec: $(FATE_DEKTEC-yes)
