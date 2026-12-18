#!/bin/sh

export LC_ALL=C

base=$(dirname $0)
. "${base}/md5.sh"

base64=tests/base64${HOSTEXECSUF}

test="${1#fate-}"
target_samples=$2
target_exec=$3
target_path=$4
command=$5
cmp=${6:-diff}
ref=${7:-"${base}/ref/fate/${test}"}
fuzz=${8:-1}
threads=${9:-1}
thread_type=${10:-frame+slice}
cpuflags=${11:-all}
cmp_shift=${12:-0}
cmp_target=${13:-0}
size_tolerance=${14:-0}
cmp_unit=${15:-2}
gen=${16:-no}
hwaccel=${17:-none}
report_type=${18:-standard}
keep=${19:-0}
test "$keep" -ge 1 || cleanfiles=${20}

outdir="tests/data/fate"
outfile="${outdir}/${test}"
errfile="${outdir}/${test}.err"
cmpfile="${outdir}/${test}.diff"
repfile="${outdir}/${test}.rep"

case $threads in
    random*)
        threads_max=${threads#random}
        [ -z "$threads_max" ] && threads_max=16
        threads=$(awk "BEGIN { srand(); print 1+int(rand() * $threads_max) }" < /dev/null)
        ;;
esac


target_path(){
    case ${1} in
    [a-zA-Z]:/*)
        echo ${1}
        ;;
    /*)
        echo ${1}
        ;;
    *)
        echo ${target_path}/${1}
        ;;
    esac
}

# $1=value1, $2=value2, $3=threshold
# prints 0 if absolute difference between value1 and value2 is <= threshold
compare(){
    awk "BEGIN { v = $1 - $2; printf ((v < 0 ? -v : v) > $3) }"
}

do_tiny_psnr(){
    psnr=$(tests/tiny_psnr${HOSTEXECSUF} "$1" "$2" $cmp_unit $cmp_shift 0) || return 1
    val=$(expr "$psnr" : ".*$3: *\([0-9.]*\)")
    size1=$(expr "$psnr" : '.*bytes: *\([0-9]*\)')
    size2=$(expr "$psnr" : '.*bytes:[ 0-9]*/ *\([0-9]*\)')
    val_cmp=$(compare $val $cmp_target $fuzz)
    size_cmp=$(compare $size1 $size2 $size_tolerance)
    if [ "$val_cmp" != 0 ] || [ "$size_cmp" != 0 ]; then
        echo "$psnr"
        if [ "$val_cmp" != 0 ]; then
            echo "$3: |$val - $cmp_target| >= $fuzz"
        fi
        if [ "$size_cmp" != 0 ]; then
            echo "size: |$size1 - $size2| >= $size_tolerance"
        fi
        return 1
    fi
}

oneoff(){
    do_tiny_psnr "$1" "$2" MAXDIFF
}

stddev(){
    do_tiny_psnr "$1" "$2" stddev
}

oneline(){
    printf '%s\n' "$1" | diff -u -b - "$2"
}

run(){
    test "${V:-0}" -gt 0 && echo "$target_exec" $target_path/"$@" >&3
    $target_exec $target_path/"$@"
}

runecho(){
    test "${V:-0}" -gt 0 && echo "$target_exec" $target_path/"$@" >&3
    $target_exec $target_path/"$@" >&3
}

run_with_temp(){
    create_tmp=$1
    process_tmp=$2
    filext=$3
    tmpfile=${outdir}/$test.$filext
    cleanfiles="$cleanfiles $tmpfile"
    run $create_tmp $tmpfile || return 1
    run $process_tmp $tmpfile
}

# Overwrite bytes at a specific offset in a binary file.
# Usage: patch_bytes file offset octal-byte-string
patch_bytes(){
    file=$1
    offset=$2
    bytes=$3
    printf "%b" "$bytes" |
        dd of="$file" bs=1 seek="$offset" conv=notrunc 2>/dev/null
}

# Like run_with_temp but applies byte patches between creation and processing,
# allowing on-the-fly generation of files with controlled header corruption.
# Patches are trailing offset/bytes pairs; multiple pairs may be specified.
# Usage: run_with_patched_temp create_cmd process_cmd ext [offset bytes ...]
run_with_patched_temp(){
    create_tmp=$1
    process_tmp=$2
    filext=$3
    tmpfile=${outdir}/$test.$filext
    cleanfiles="$cleanfiles $tmpfile"
    shift 3
    run $create_tmp $tmpfile || return 1
    while [ $# -ge 2 ]; do
        patch_bytes "$tmpfile" "$1" "$2"
        shift 2
    done
    run $process_tmp $tmpfile
}

probefmt(){
    run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads -show_entries format=format_name -print_format default=nw=1:nk=1 "$@"
}

probecodec(){
    run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads -show_entries stream=codec_name -print_format default=nw=1:nk=1 "$@"
}

probeaudiostream(){
    run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads -show_entries stream=codec_name,codec_time_base,sample_fmt,channels,channel_layout:side_data "$@"
}

probetags(){
    run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads -show_entries format_tags "$@"
}

runlocal(){
    test "${V:-0}" -gt 0 && echo ${base}/"$@" ${base} >&3
    ${base}/"$@" ${base}
}

probeframes(){
    run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads -show_frames "$@"
}

probechapters(){
    run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads -show_chapters "$@"
}

probe(){
    run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads "$@"
}

probegaplessinfo(){
    filename="$1"
    shift
    run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads -select_streams a -show_entries format=start_time,duration:stream=index,start_pts,duration_ts "$filename" "$@"
    pktfile1="${outdir}/${test}.pkts"
    framefile1="${outdir}/${test}.frames"
    cleanfiles="$cleanfiles $pktfile1 $framefile1"
    run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads -select_streams a -of compact -count_packets -show_entries packet=pts,dts,duration,flags:packet_side_data:stream=nb_read_packets "$filename" "$@" > "$pktfile1"
    head -n 8 "$pktfile1"
    tail -n 9 "$pktfile1"
    run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads -select_streams a -of compact -count_frames -show_entries frame=pts,pkt_dts,best_effort_timestamp,pkt_duration,nb_samples:stream=nb_read_frames "$filename" "$@" > "$framefile1"
    head -n 8 "$framefile1"
    tail -n 9 "$framefile1"
}

ffmpeg(){
    dec_opts="-hwaccel $hwaccel -threads $threads -thread_type $thread_type"
    ffmpeg_args="-nostdin -nostats -noauto_conversion_filters -cpuflags $cpuflags"
    for arg in $@; do
        [ x${arg} = x-i ] && ffmpeg_args="${ffmpeg_args} ${dec_opts}"
        ffmpeg_args="${ffmpeg_args} ${arg}"
    done
    run ffmpeg${PROGSUF}${EXECSUF} ${ffmpeg_args}
}

ffprobe_demux(){
    filename=$1
    shift
    print_filename=$(basename "$filename")
    run ffprobe${PROGSUF}${EXECSUF} -print_filename "${print_filename}" \
        -of compact -bitexact -threads $threads -show_format -show_streams -show_packets  \
        -show_data_hash CRC32 "$filename" "$@"
}

framecrc(){
    ffmpeg "$@" -bitexact -f framecrc -
}

ffmetadata(){
    ffmpeg "$@" -bitexact -f ffmetadata -
}

framemd5(){
    ffmpeg "$@" -bitexact -f framemd5 -
}

crc(){
    ffmpeg "$@" -f crc -
}

md5pipe(){
    ffmpeg "$@" md5:
}

md5(){
    encfile="${outdir}/${test}.out"
    cleanfiles="$cleanfiles $encfile"
    ffmpeg -y "$@" $(target_path $encfile) || return
    do_md5sum $encfile | awk '{print $1}'
}

# sdi_copy ARGS... makes an .sdi file from ARGS with the sdi muxer, copies it into
# another with -c copy, and gives the md5 of the copy, which must be that of the file.
sdi_copy(){
    srcfile="${outdir}/${test}.sdi"
    cleanfiles="$cleanfiles $srcfile"
    ffmpeg -y "$@" -f sdi $(target_path $srcfile) || return
    ffmpeg -i $(target_path $srcfile) -c copy -flags +bitexact -fflags +bitexact -f sdi md5:
}

# sdi_copy_std STANDARD ARGS... is sdi_copy with the sdi standard STANDARD for the copy,
# which does not choose 3G level B by itself.
sdi_copy_std(){
    standard=$1
    shift
    srcfile="${outdir}/${test}.sdi"
    cleanfiles="$cleanfiles $srcfile"
    ffmpeg -y "$@" -f sdi $(target_path $srcfile) || return
    ffmpeg -i $(target_path $srcfile) -c copy -flags +bitexact -fflags +bitexact \
        -sdi_standard $standard -f sdi md5:
}

# sdi_copy_v210 ARGS... is sdi_copy with the demuxer's video as v210 packets.
sdi_copy_v210(){
    srcfile="${outdir}/${test}.sdi"
    cleanfiles="$cleanfiles $srcfile"
    ffmpeg -y "$@" -f sdi $(target_path $srcfile) || return
    ffmpeg -v210 1 -i $(target_path $srcfile) -c copy -flags +bitexact -fflags +bitexact -f sdi md5:
}

# sdi_roundtrip ARGS... makes an .sdi file from ARGS with the sdi muxer, and gives the
# framemd5 of the images and the audio the sdi demuxer reads back from it.
sdi_roundtrip(){
    srcfile="${outdir}/${test}.sdi"
    cleanfiles="$cleanfiles $srcfile"
    ffmpeg -y "$@" -f sdi $(target_path $srcfile) || return
    framemd5 -i $(target_path $srcfile) -map 0 -c:v rawvideo -c:a pcm_s24le
}

# sdi_roundtrip_noheader STANDARD ARGS... is sdi_roundtrip for frames without the file
# header, which the demuxer reads as the sdi standard STANDARD.
sdi_roundtrip_noheader(){
    standard=$1
    shift
    srcfile="${outdir}/${test}.sdi"
    cleanfiles="$cleanfiles $srcfile"
    ffmpeg -y "$@" -no_header 1 -f sdi $(target_path $srcfile) || return
    framemd5 -no_header 1 -sdi_standard $standard -f sdi -i $(target_path $srcfile) \
        -map 0 -c:v rawvideo -c:a pcm_s24le
}

# The colour properties and sample aspect ratio that sdi_colour and dektec_sdi_colour
# list, of the video stream and of each frame.
SDI_COLOUR_ENTRIES=stream=sample_aspect_ratio,color_range,color_space,color_transfer,color_primaries:frame=sample_aspect_ratio,color_range,color_space,color_transfer,color_primaries

# sdi_colour ARGS... makes an .sdi file from ARGS with the sdi muxer, and lists the
# colour properties and sample aspect ratio the sdi demuxer reads back from its payload
# ID: those of the video stream, and of its first two frames.
sdi_colour(){
    srcfile="${outdir}/${test}.sdi"
    cleanfiles="$cleanfiles $srcfile"
    ffmpeg -y "$@" -f sdi $(target_path $srcfile) || return
    run ffprobe${PROGSUF}${EXECSUF} -bitexact -v error -select_streams v \
        -read_intervals %+#2 -show_entries $SDI_COLOUR_ENTRIES -of compact \
        $(target_path $srcfile)
}

# sdi_smpte2038 API PROFILE RATE_NUM RATE_DEN ARGS... has the program API, of
# tests/api/api-smpte2038-test.c, write an MPEG-TS file with an ST 2038 stream of 3
# frames of PROFILE at RATE_NUM/RATE_DEN; makes an .sdi file with the sdi muxer from the
# video of ARGS and that stream; and lists the ancillary packets the sdi demuxer reads
# back from it, and those of the ST 2038 stream it gives, copied into MPEG-TS.
sdi_smpte2038(){
    api=$1
    profile=$2
    num=$3
    den=$4
    shift 4
    srcfile="${outdir}/${test}.ts"
    sdifile="${outdir}/${test}.sdi"
    tsfile="${outdir}/${test}-out.ts"
    cleanfiles="$cleanfiles $srcfile $sdifile $tsfile"
    run $api write $(target_path $srcfile) $profile $num $den 3 || return
    ffmpeg -y -i $(target_path $srcfile) "$@" -map 1:v -map 0:d -c:d copy \
        -f sdi $(target_path $sdifile) || return
    echo "sdi demuxer:"
    run $api read $(target_path $sdifile) sdi smpte2038=1 || return
    ffmpeg -y -f sdi -smpte2038 1 -i $(target_path $sdifile) -map 0:d -c copy \
        -flags +bitexact -fflags +bitexact -f mpegts $(target_path $tsfile) || return
    echo "mpegts:"
    run $api read $(target_path $tsfile)
}

# A path for an environment variable, which MSYS2 does not translate for a Windows
# program as it translates its arguments.
dektec_env_path(){
    p=$(target_path $1)
    command -v cygpath >/dev/null 2>&1 && p=$(cygpath -m "$p")
    echo "$p"
}

# DekTec's devices on CDTAPI's emulated DTA-2178, serial 9217800001, which sends to and
# receives from files. dektec_sdi_out PORT ARGS... sends ARGS' output through port PORT
# and gives the md5 of what the port sent.
dektec_sdi_out(){
    port=$1
    shift
    sinkfile="${outdir}/${test}.sdi"
    cleanfiles="$cleanfiles $sinkfile"
    rm -f $sinkfile
    CDTAPI_SIM=1 CDTAPI_SIM_SDI_SINK=$port:$(dektec_env_path $sinkfile) \
        ffmpeg "$@" -realtime 0 -f dektec 9217800001:$port || return
    do_md5sum $sinkfile | awk '{print $1}'
}

# dektec_sdi_in_v210 VIDSTD FRAMES ARGS... is dektec_sdi_in with the input's video as
# v210 packets, which FFmpeg's v210 decoder makes images of.
dektec_sdi_in_v210(){
    vidstd=$1
    frames=$2
    shift 2
    srcfile="${outdir}/${test}.sdi"
    cleanfiles="$cleanfiles $srcfile"
    ffmpeg -y "$@" -bitexact -f sdi -no_header 1 $(target_path $srcfile) || return
    CDTAPI_SIM=1 CDTAPI_SIM_SDI_SOURCE=1:$vidstd:$(dektec_env_path $srcfile) \
        framemd5 -v210 1 -f dektec -i 9217800001:1 -frames:v $frames -map 0 -c:v rawvideo -c:a pcm_s24le
}

# dektec_sdi_copy_out PORT ARGS... makes an .sdi file from ARGS with the sdi muxer, sends
# it with -c copy through port PORT and gives the md5 of what the port sent.
dektec_sdi_copy_out(){
    port=$1
    shift
    srcfile="${outdir}/${test}.src.sdi"
    sinkfile="${outdir}/${test}.sdi"
    cleanfiles="$cleanfiles $srcfile $sinkfile"
    rm -f $sinkfile
    ffmpeg -y "$@" -f sdi $(target_path $srcfile) || return
    CDTAPI_SIM=1 CDTAPI_SIM_SDI_SINK=$port:$(dektec_env_path $sinkfile) \
        ffmpeg -i $(target_path $srcfile) -c copy -realtime 0 -f dektec 9217800001:$port || return
    do_md5sum $sinkfile | awk '{print $1}'
}

# dektec_sdi_copy_out_std PORT STANDARD ARGS... is dektec_sdi_copy_out with the sdi
# standard STANDARD for the file and the port, which a copy does not choose by itself
# when it is 3G level B.
dektec_sdi_copy_out_std(){
    port=$1
    standard=$2
    shift 2
    srcfile="${outdir}/${test}.src.sdi"
    sinkfile="${outdir}/${test}.sdi"
    cleanfiles="$cleanfiles $srcfile $sinkfile"
    rm -f $sinkfile
    ffmpeg -y "$@" -sdi_standard $standard -f sdi $(target_path $srcfile) || return
    CDTAPI_SIM=1 CDTAPI_SIM_SDI_SINK=$port:$(dektec_env_path $sinkfile) \
        ffmpeg -i $(target_path $srcfile) -c copy -sdi_standard $standard \
        -realtime 0 -f dektec 9217800001:$port || return
    do_md5sum $sinkfile | awk '{print $1}'
}

# dektec_sdi_colour VIDSTD STANDARD ARGS... sends ARGS' output in the sdi standard
# STANDARD through port 3 into a file, plays that file on port 1 as the video standard
# VIDSTD, and lists the colour properties and sample aspect ratio the input gives: those
# of the video stream, from the payload ID it detected, and of the first two frames.
dektec_sdi_colour(){
    vidstd=$1
    standard=$2
    shift 2
    srcfile="${outdir}/${test}.sdi"
    cleanfiles="$cleanfiles $srcfile"
    rm -f $srcfile
    CDTAPI_SIM=1 CDTAPI_SIM_SDI_SINK=3:$(dektec_env_path $srcfile) \
        ffmpeg "$@" -sdi_standard $standard -realtime 0 -f dektec 9217800001:3 || return
    CDTAPI_SIM=1 CDTAPI_SIM_REALTIME=0 CDTAPI_SIM_SDI_SOURCE=1:$vidstd:$(dektec_env_path $srcfile) \
        run ffprobe${PROGSUF}${EXECSUF} -bitexact -v error -select_streams v \
        -read_intervals %+#2 -show_entries $SDI_COLOUR_ENTRIES -of compact \
        -f dektec 9217800001:1
}

# dektec_sdi_smpte2038 API VIDSTD STANDARD PROFILE RATE_NUM RATE_DEN ARGS... has the
# program API write an MPEG-TS file with an ST 2038 stream of 10 frames of PROFILE at
# RATE_NUM/RATE_DEN, as many as ARGS' 0.4 seconds at 25 Hz; sends the video and audio of ARGS with that stream in the sdi
# standard STANDARD through port 3 into a file; plays that file on port 1 as the video
# standard VIDSTD; and lists the ancillary packets of the first frames of the ST 2038
# stream the input gives, copied into MPEG-TS until 12 of its packets went out.
dektec_sdi_smpte2038(){
    api=$1
    vidstd=$2
    standard=$3
    profile=$4
    num=$5
    den=$6
    shift 6
    srcfile="${outdir}/${test}.ts"
    sdifile="${outdir}/${test}.sdi"
    tsfile="${outdir}/${test}-out.ts"
    cleanfiles="$cleanfiles $srcfile $sdifile $tsfile"
    rm -f $sdifile
    run $api write $(target_path $srcfile) $profile $num $den 10 || return
    CDTAPI_SIM=1 CDTAPI_SIM_SDI_SINK=3:$(dektec_env_path $sdifile) \
        ffmpeg -i $(target_path $srcfile) "$@" -map 1:v -map 2:a -map 0:d -c:d copy \
        -sdi_standard $standard -realtime 0 -f dektec 9217800001:3 || return
    CDTAPI_SIM=1 CDTAPI_SIM_REALTIME=0 CDTAPI_SIM_SDI_SOURCE=1:$vidstd:$(dektec_env_path $sdifile) \
        ffmpeg -y -f dektec -smpte2038 1 -i 9217800001:1 -map 0:d -c copy -frames:d 12 \
        -flags +bitexact -fflags +bitexact -f mpegts $(target_path $tsfile) || return
    run $api read $(target_path $tsfile)
}

# dektec_sdi_loop VIDSTD STANDARD FRAMES ARGS... sends ARGS' output in the sdi standard
# STANDARD through port 3 into a file, plays that file on port 1 as the video standard
# VIDSTD, a DTAPI_VIDSTD_ name, and gives the framemd5 of the first FRAMES video frames
# port 1 receives, and the audio with them. The file holds what the card sent, as the
# emulated card's source takes it, and the source waits for the reads, so that a slow
# build misses no frame.
dektec_sdi_loop(){
    vidstd=$1
    standard=$2
    frames=$3
    shift 3
    srcfile="${outdir}/${test}.sdi"
    cleanfiles="$cleanfiles $srcfile"
    rm -f $srcfile
    CDTAPI_SIM=1 CDTAPI_SIM_SDI_SINK=3:$(dektec_env_path $srcfile) \
        ffmpeg "$@" -sdi_standard $standard -realtime 0 -f dektec 9217800001:3 || return
    CDTAPI_SIM=1 CDTAPI_SIM_REALTIME=0 CDTAPI_SIM_SDI_SOURCE=1:$vidstd:$(dektec_env_path $srcfile) \
        framemd5 -f dektec -i 9217800001:1 -frames:v $frames -map 0 -c:v rawvideo -c:a pcm_s24le
}

# dektec_sdi_in VIDSTD FRAMES ARGS... makes frames of the video standard VIDSTD, a
# DTAPI_VIDSTD_ name, from ARGS with the sdi muxer, plays them on port 1 and gives the
# framemd5 of the first FRAMES video frames port 1 receives, and the audio with them.
dektec_sdi_in(){
    vidstd=$1
    frames=$2
    shift 2
    srcfile="${outdir}/${test}.sdi"
    cleanfiles="$cleanfiles $srcfile"
    ffmpeg -y "$@" -bitexact -f sdi -no_header 1 $(target_path $srcfile) || return
    CDTAPI_SIM=1 CDTAPI_SIM_SDI_SOURCE=1:$vidstd:$(dektec_env_path $srcfile) \
        framemd5 -f dektec -i 9217800001:1 -frames:v $frames -map 0 -c:v rawvideo -c:a pcm_s24le
}

# dektec_sdi_in_std VIDSTD STANDARD FRAMES SKIP ARGS... makes a file of the sdi standard
# STANDARD from ARGS with the sdi muxer, plays it on port 1 as the video standard VIDSTD
# and gives the framemd5 of the first FRAMES video frames port 1 receives, and the audio
# with them. The source waits for the reads, so that a slow build misses no frame. SKIP
# is "-", or a number of frames after which the port loses one, of 3G level B a
# picture.
dektec_sdi_in_std(){
    vidstd=$1
    standard=$2
    frames=$3
    skip=$4
    shift 4
    srcfile="${outdir}/${test}.sdi"
    cleanfiles="$cleanfiles $srcfile"
    skipvalue=
    [ "$skip" != "-" ] && skipvalue=1:$skip
    ffmpeg -y "$@" -bitexact -sdi_standard $standard -f sdi -no_header 1 \
        $(target_path $srcfile) || return
    CDTAPI_SIM=1 CDTAPI_SIM_REALTIME=0 CDTAPI_SIM_SDI_SKIP=$skipvalue \
        CDTAPI_SIM_SDI_SOURCE=1:$vidstd:$(dektec_env_path $srcfile) \
        framemd5 -f dektec -i 9217800001:1 -frames:v $frames -map 0 -c:v rawvideo -c:a pcm_s24le
}

# dektec_sdi_out_demux PORT STANDARD ARGS... sends ARGS' output in the sdi standard
# STANDARD through port PORT, and gives the framemd5 of what the port sent, read with
# the sdi demuxer.
dektec_sdi_out_demux(){
    port=$1
    standard=$2
    shift 2
    sinkfile="${outdir}/${test}.sdi"
    cleanfiles="$cleanfiles $sinkfile"
    rm -f $sinkfile
    CDTAPI_SIM=1 CDTAPI_SIM_SDI_SINK=$port:$(dektec_env_path $sinkfile) \
        ffmpeg "$@" -sdi_standard $standard -realtime 0 -f dektec 9217800001:$port || return
    framemd5 -no_header 1 -sdi_standard $standard -f sdi -i $(target_path $sinkfile) \
        -map 0 -c:v rawvideo -c:a pcm_s24le
}

# dektec_sdi_out_starve PORT FRAMES ARGS... sends ARGS' output through port PORT, which
# runs out of frames once it has sent FRAMES, and says whether the output started again
# after the underflow and sent the rest.
dektec_sdi_out_starve(){
    port=$1
    frames=$2
    shift 2
    logfile="${outdir}/${test}.log"
    cleanfiles="$cleanfiles $logfile"
    CDTAPI_SIM=1 CDTAPI_SIM_SDI_STARVE=$port:$frames:1 \
        ffmpeg "$@" -realtime 0 -f dektec 9217800001:$port 2> $logfile || return
    if grep -q "ran out of frames to send" $logfile; then
        echo "started again after an underflow"
    else
        echo "no underflow"
    fi
}

# dektec_sdi_out_realtime PORT MIN ARGS... sends ARGS' output through port PORT with the
# output's realtime option on, as it is by default, and says whether the output sent at
# least MIN frames of the source. How many frames are dropped at the start depends on
# the machine, so the test does not count them. It does not ask that the card never ran
# out of frames either: the emulated card's commands wait for each other, on Windows for
# 16 ms at a time, so that on a machine with few processors it can run out, after which
# the output starts again.
dektec_sdi_out_realtime(){
    port=$1
    min=$2
    shift 2
    logfile="${outdir}/${test}.log"
    cleanfiles="$cleanfiles $logfile"
    CDTAPI_SIM=1 ffmpeg "$@" -v verbose -f dektec 9217800001:$port 2> $logfile || return
    sent=$(sed -n 's/.*Sent: frames=\([0-9]*\) .*/\1/p' $logfile)
    if [ "${sent:-0}" -ge $min ]; then
        echo "sent on the clock of the card"
    else
        echo "sent ${sent:-no} frames"
    fi
}

pcm(){
    ffmpeg -auto_conversion_filters "$@" -vn -f s16le -
}

fmtstdout(){
    fmt=$1
    shift 1
    ffmpeg -bitexact "$@" -bitexact -f $fmt -
}

enc_dec_pcm(){
    out_fmt=$1
    dec_fmt=$2
    pcm_fmt=$3
    src_file=$(target_path $4)
    shift 4
    encfile="${outdir}/${test}.${out_fmt}"
    cleanfiles="$cleanfiles $encfile"
    encfile=$(target_path ${encfile})
    ffmpeg -auto_conversion_filters -i $src_file "$@" -f $out_fmt -y ${encfile} || return
    ffmpeg -auto_conversion_filters -bitexact -i ${encfile} -c:a pcm_${pcm_fmt} -fflags +bitexact -f ${dec_fmt} -
}

SCALE_FLAGS="+accurate_rnd+bitexact"
FLAGS="-flags +bitexact -sws_flags $SCALE_FLAGS -fflags +bitexact"
DEC_OPTS="-threads $threads -thread_type $thread_type -idct simple $FLAGS"
ENC_OPTS="-threads 1        -idct simple -dct fastint"

enc_dec(){
    enc_fmt_in=$1
    srcfile=$2
    enc_fmt_out=$3
    enc_opt_out=$4
    dec_fmt_out=$5
    dec_opt_out=$6
    dec_opt_in=$7
    ffprobe_opts=$8
    twopass=$9
    encfile="${outdir}/${test}.${enc_fmt_out}"
    decfile="${outdir}/${test}.out.${dec_fmt_out}"
    cleanfiles="$cleanfiles $decfile"
    test "$keep" -ge 1 || cleanfiles="$cleanfiles $encfile"
    tsrcfile=$(target_path $srcfile)
    tencfile=$(target_path $encfile)
    tdecfile=$(target_path $decfile)

    if [ -n "$twopass" ]; then
        logfile_prefix="${outdir}/${test}.pass1"
        cleanfiles="$cleanfiles ${logfile_prefix}-0.log"
        tlogfile_prefix=$(target_path $logfile_prefix)
        ffmpeg -auto_conversion_filters -f $enc_fmt_in $DEC_OPTS -i $tsrcfile  \
            $ENC_OPTS $enc_opt_out $FLAGS -pass 1 -passlogfile $tlogfile_prefix \
            -f $enc_fmt_out -y $tencfile || return
        enc_opt_out="$enc_opt_out -pass 2 -passlogfile $tlogfile_prefix"
    fi

    ffmpeg -auto_conversion_filters -f $enc_fmt_in $DEC_OPTS -i $tsrcfile $ENC_OPTS $enc_opt_out $FLAGS \
        -f $enc_fmt_out -y $tencfile || return
    do_md5sum $encfile
    echo $(wc -c $encfile)
    ffmpeg -auto_conversion_filters $dec_opt_in $DEC_OPTS -i $tencfile $ENC_OPTS $dec_opt_out $FLAGS \
        -f $dec_fmt_out -y $tdecfile || return
    do_md5sum $decfile
    tests/tiny_psnr${HOSTEXECSUF} $srcfile $decfile $cmp_unit $cmp_shift
    test -z "$ffprobe_opts" || \
        run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads $ffprobe_opts $tencfile || return
}

transcode(){
    src_fmt=$1
    srcfile=$2
    enc_fmt=$3
    enc_opt=$4
    final_encode=$5
    ffprobe_opts=$6
    additional_input=$7
    final_decode=$8
    enc_opt_in=$9
    final_encode_muxer="${10}"
    test -z "$additional_input" || additional_input="$DEC_OPTS $additional_input"
    test -z "$final_encode_muxer" && final_encode_muxer="framecrc"
    encfile="${outdir}/${test}.${enc_fmt}"
    test $keep -ge 1 || cleanfiles="$cleanfiles $encfile"
    # lavfi graphs are not file paths, so do not run them through target_path.
    if [ "$src_fmt" = "lavfi" ]; then
        tsrcfile="$srcfile"
    else
        tsrcfile=$(target_path $srcfile)
    fi
    tencfile=$(target_path $encfile)
    ffmpeg -f $src_fmt $DEC_OPTS $enc_opt_in -i $tsrcfile $additional_input \
           $ENC_OPTS $enc_opt $FLAGS -f $enc_fmt -y $tencfile || return
    do_md5sum $encfile
    echo $(wc -c $encfile)
    ffmpeg $DEC_OPTS $final_decode -i $tencfile $ENC_OPTS $FLAGS $final_encode \
        -f $final_encode_muxer - || return
    test -z "$ffprobe_opts" || \
        run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads $ffprobe_opts $tencfile || return
}

stream_demux(){
    src_fmt=$1
    srcfile=$2
    src_opts=$3
    enc_opts=$4
    ffprobe_opts=$5
    tsrcfile=$(target_path $srcfile)
    ffmpeg $DEC_OPTS -f $src_fmt $src_opts -i $tsrcfile $ENC_OPTS $FLAGS $enc_opts \
        -f framecrc - || return
    test -z "$ffprobe_opts" || \
        run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads $ffprobe_opts $tsrcfile || return
}

stream_remux(){
    src_fmt=$1
    srcfile=$2
    src_opts=$3
    enc_fmt=$4
    stream_maps=$5
    final_decode=$6
    final_encode=$7
    ffprobe_opts=$8
    encfile="${outdir}/${test}.${enc_fmt}"
    test $keep -ge 1 || cleanfiles="$cleanfiles $encfile"
    tsrcfile=$(target_path $srcfile)
    tencfile=$(target_path $encfile)
    ffmpeg -f $src_fmt $src_opts -i $tsrcfile $stream_maps -codec copy $FLAGS \
        -f $enc_fmt -y $tencfile || return
    do_md5sum $encfile
    echo $(wc -c $encfile)
    ffmpeg $DEC_OPTS $final_decode -i $tencfile $ENC_OPTS $FLAGS $final_encode \
        -f framecrc - || return
    test -z "$ffprobe_opts" || \
        run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads $ffprobe_opts $tencfile || return
}

# this function is for testing external encoders,
# where the precise output is not controlled by us
# we can still test e.g. that the output can be decoded correctly
enc_external(){
    srcfile=$1
    enc_fmt=$2
    enc_opt=$3
    probe_opt=$4

    srcfile=$(target_path $srcfile)
    encfile=$(target_path "${outdir}/${test}.${enc_fmt}")
    test "$keep" -ge 1 || cleanfiles="$cleanfiles $encfile"

    ffmpeg -i $srcfile $enc_opt -f $enc_fmt -y $encfile || return
    run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads $probe_opt $encfile || return
}

# FIXME: There is a certain duplication between the avconv-related helper
# functions above and below that should be refactored.
ffmpeg2="$target_exec ${target_path}/ffmpeg${PROGSUF}${EXECSUF}"
raw_src="${target_path}/tests/vsynth1/%02d.pgm"
pcm_src="${target_path}/tests/data/asynth1.sw"

[ "${V-0}" -gt 0 ] && echov=echov || echov=:

echov(){
    echo "$@" >&3
}

AVCONV_OPTS="-nostdin -nostats -noauto_conversion_filters -y -cpuflags $cpuflags -filter_threads $threads"
COMMON_OPTS="-flags +bitexact -idct simple -sws_flags $SCALE_FLAGS -fflags +bitexact"
DEC_OPTS="$COMMON_OPTS -threads $threads"
ENC_OPTS="$COMMON_OPTS -threads 1 -dct fastint"

run_avconv(){
    $echov $ffmpeg2 $AVCONV_OPTS $*
    $ffmpeg2 $AVCONV_OPTS $*
}

do_avconv(){
    f="$1"
    shift
    set -- $* ${target_path}/$f
    run_avconv $* || return
    do_md5sum $f
    echo $(wc -c $f)
}

do_avconv_crc(){
    f="$1"
    shift
    printf "%s " "$f"
    run_avconv $* -f crc -
}

lavf_audio(){
    t="${test#lavf-}"
    outdir="tests/data/lavf"
    file=${outdir}/lavf.$t
    test "$keep" -ge 1 || cleanfiles="$cleanfiles $file"
    do_avconv $file -auto_conversion_filters $DEC_OPTS $1 -ar 44100 -f s16le -i $pcm_src \
              "$ENC_OPTS -metadata title=lavftest" -t 1 -qscale 10 $2 || return
    test "$4" = "disable_crc" ||
        do_avconv_crc $file -auto_conversion_filters $DEC_OPTS $3 -i $target_path/$file
}

lavf_container(){
    t="${test#lavf-}"
    outdir="tests/data/lavf"
    file=${outdir}/lavf.$t
    test "$keep" -ge 1 || cleanfiles="$cleanfiles $file"
    do_avconv $file -auto_conversion_filters $DEC_OPTS -f image2 -c:v pgmyuv -i $raw_src $DEC_OPTS \
              -ar 44100 -f s16le $1 -i $pcm_src "$ENC_OPTS -metadata title=lavftest" -b:a 64k -t 1 -qscale:v 10 $2 || return
    test "$3" = "disable_crc" ||
        do_avconv_crc $file -auto_conversion_filters $DEC_OPTS -i $target_path/$file $3
}

lavf_container_attach() {          lavf_container "" "$1 -attach ${raw_src%/*}/00.pgm -metadata:s:t mimetype=image/x-portable-greymap"; }
lavf_container_timecode_nodrop() { lavf_container "" "$1 -timecode 02:56:14:13"; }
lavf_container_timecode_drop()   { lavf_container "" "$1 -timecode 02:56:14.13 -r 30000/1001"; }

lavf_container_timecode()
{
    lavf_container_timecode_nodrop "$@"
    lavf_container_timecode_drop "$@"
    lavf_container "" "$1"
}

lavf_container_fate()
{
    t="${test#lavf-fate-}"
    outdir="tests/data/lavf-fate"
    file=${outdir}/lavf.$t
    cleanfiles="$cleanfiles $file"
    input="${target_samples}/$1"
    ffprobe_opts=$5
    do_avconv $file -auto_conversion_filters $DEC_OPTS $2 -i "$input" \
              "$ENC_OPTS -metadata title=lavftest" $3 -vcodec copy -acodec copy || return
    do_avconv_crc $file -auto_conversion_filters $DEC_OPTS -i $target_path/$file $4
    test -z "$ffprobe_opts" || \
        run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads $ffprobe_opts $file || return
}

lavf_image(){
    no_file_checksums="$3"
    nb_frames=13
    t="${test#lavf-}"
    outdir="tests/data/images/$t"
    mkdir -p "$outdir"
    file=${outdir}/%02d.$t
    if [ "$keep" -lt 1 ]; then
        for i in `seq $nb_frames`; do
            filename=`printf "$file" $i`
            cleanfiles="$cleanfiles $filename"
        done
    fi
    run_avconv $DEC_OPTS -f image2 -c:v pgmyuv -i $raw_src $1 \
              "$ENC_OPTS -metadata title=lavftest" -vf scale -frames $nb_frames \
              -y -qscale 10 $target_path/$file || return
    if [ -z "$no_file_checksums" ]; then
        do_md5sum ${outdir}/02.$t
        echo $(wc -c ${outdir}/02.$t)
    fi
    do_avconv_crc $file -auto_conversion_filters $DEC_OPTS $2 -i $target_path/$file $2
}

lavf_image2pipe(){
    t="${test#lavf-}"
    t="${t%pipe}"
    outdir="tests/data/lavf"
    file=${outdir}/${t}pipe.$t
    do_avconv $file -auto_conversion_filters $DEC_OPTS -f image2 -c:v pgmyuv -i $raw_src \
              -f image2pipe "$ENC_OPTS -metadata title=lavftest" -t 1 -qscale 10 || return
    do_avconv_crc $file -auto_conversion_filters $DEC_OPTS -f image2pipe -i $target_path/$file
}

img2_update_filemtime(){
    outdir="tests/data/lavf"
    file=${outdir}/img2_mtime_%03d.pgm
    cleanfiles="$cleanfiles ${outdir}/img2_mtime_001.pgm ${outdir}/img2_mtime_002.pgm ${outdir}/img2_mtime_003.pgm"
    ffmpeg -f lavfi -i "color=c=black:s=2x2:r=1:d=3,format=gray8" \
           -c:v pgm \
           -metadata creation_time="2024-01-01T00:00:00.000000Z" \
           -update_filemtime 1 \
           -y $file || return
    probe -f image2 -ts_from_file sec \
          -show_entries packet=pts \
          -of csv=p=0 \
          -i $file
}

lavf_video(){
    t="${test#lavf-}"
    outdir="tests/data/lavf"
    file=${outdir}/lavf.$t
    test "$keep" -ge 1 || cleanfiles="$cleanfiles $file"
    do_avconv $file -auto_conversion_filters $DEC_OPTS -f image2 -c:v pgmyuv -i $raw_src \
              "$ENC_OPTS -metadata title=lavftest" -t 1 -qscale 10 $1 $2 || return
    do_avconv_crc $file -auto_conversion_filters $DEC_OPTS -i $target_path/$file $1
}

refcmp_metadata(){
    refcmp=$1
    pixfmt=$2
    fuzz=${3:-0.001}
    ffmpeg -auto_conversion_filters $FLAGS $ENC_OPTS \
        -lavfi "testsrc2=size=300x200:rate=1:duration=5,format=${pixfmt},split[ref][tmp];[tmp]avgblur=4[enc];[enc][ref]${refcmp},metadata=print:file=-" \
        -f null /dev/null | awk -v ref=${ref} -v fuzz=${fuzz} -f ${base}/refcmp-metadata.awk -
}

cmp_metadata(){
    refcmp=$1
    pixfmt=$2
    fuzz=${3:-0.001}
    ffmpeg $FLAGS $ENC_OPTS \
        -lavfi "testsrc2=size=300x200:rate=1:duration=5,format=${pixfmt},${refcmp},metadata=print:file=-" \
        -f null /dev/null | awk -v ref=${ref} -v fuzz=${fuzz} -f ${base}/refcmp-metadata.awk -
}

refcmp_metadata_files(){
    file1=$1
    file2=$2
    refcmp=$3
    pixfmt=$4
    fuzz=${5:-0.001}
    ffmpeg -auto_conversion_filters $FLAGS -i $file1 $FLAGS -i $file2 $ENC_OPTS \
        -lavfi "[0:v]format=${pixfmt}[v0];[1:v]format=${pixfmt}[v1];[v0][v1]${refcmp},metadata=print:file=-" \
        -f null /dev/null | awk -v ref=${ref} -v fuzz=${fuzz} -f ${base}/refcmp-metadata.awk -
}

refcmp_metadata_transcode(){
    srcfile=$1
    enc_opt=$2
    enc_fmt=$3
    enc_ext=$4
    shift 4
    encfile="${outdir}/${test}.${enc_ext}"
    cleanfiles="$cleanfiles $encfile"
    tsrcfile=$(target_path $srcfile)
    tencfile=$(target_path $encfile)
    ffmpeg $DEC_OPTS -i $tsrcfile $ENC_OPTS $enc_opt $FLAGS -y -f $enc_fmt $tencfile || return
    refcmp_metadata_files $tencfile $tsrcfile "$@"
}

pixfmt_conversion(){
    conversion="${test#pixfmt-}"
    outdir="tests/data/pixfmt"
    raw_dst="$outdir/$conversion.out.yuv"
    file=${outdir}/${conversion}.yuv
    cleanfiles="$cleanfiles $raw_dst $file"
    run_avconv $DEC_OPTS -r 1 -f image2 -c:v pgmyuv -i $raw_src \
               $ENC_OPTS -f rawvideo -t 1 -s 352x288 -pix_fmt $conversion $target_path/$raw_dst || return
    do_avconv $file $DEC_OPTS -f rawvideo -s 352x288 -pix_fmt $conversion -i $target_path/$raw_dst \
              $ENC_OPTS -f rawvideo -s 352x288 -pix_fmt yuv444p -color_range mpeg
}

pixfmt_conversion_ext(){
    prefix=$1
    suffix=$2
    color_range="${test#pixfmt-}"
    color_range=${color_range%-*}
    conversion="${test#pixfmt-$color_range-}"
    outdir="tests/data/pixfmt"
    file=${outdir}/${color_range}-${conversion}.yuv
    cleanfiles="$cleanfiles $file"
    do_avconv $file $DEC_OPTS -lavfi ${prefix}testsrc=s=352x288,format=${color_range},scale=flags=$SCALE_FLAGS:sws_dither=none,format=$conversion \
              $ENC_OPTS -t 1 -f rawvideo -s 352x288 -pix_fmt ${color_range}${suffix} -color_range mpeg
}

pixdesc(){
    pix_fmt=${test#filter-pixdesc-}
    label=${test#filter-}
    raw_src="${target_path}/tests/vsynth1/%02d.pgm"

    md5file1="${outdir}/${test}-1.md5"
    md5file2="${outdir}/${test}-2.md5"
    cleanfiles="$cleanfiles $md5file1 $md5file2"

    ffmpeg $DEC_OPTS -f image2 -vcodec pgmyuv -i $raw_src \
        $FLAGS $ENC_OPTS -vf "scale,format=$pix_fmt" -vcodec rawvideo -frames:v 5 \
        "-pix_fmt $pix_fmt" -f nut md5:$md5file1
    ffmpeg $DEC_OPTS -f image2 -vcodec pgmyuv -i $raw_src \
        $FLAGS $ENC_OPTS -vf "scale,format=$pix_fmt,pixdesctest" -vcodec rawvideo -frames:v 5 \
        "-pix_fmt $pix_fmt" -f nut md5:$md5file2

    diff -q $md5file1 $md5file2 || return
    printf '%-20s' $label
    cat $md5file1
}

video_filter(){
    filters=$1
    shift
    label=${test#filter-}
    raw_src="${target_path}/tests/vsynth1/%02d.pgm"
    printf '%-20s' $label
    ffmpeg $DEC_OPTS -f image2 -vcodec pgmyuv -i $raw_src \
        $FLAGS $ENC_OPTS -vf "$filters" -vcodec rawvideo -frames:v 5 $* -f nut md5:
}

pixfmts(){
    filter=${test#filter-pixfmts-}
    filter=${filter%_*}
    filter_args=$1
    prefilter_chain=$2
    nframes=${3:-1}

    showfiltfmts="$target_exec $target_path/libavfilter/tests/filtfmts${EXECSUF}"
    scale_exclude_fmts=${outfile}_scale_exclude_fmts
    scale_in_fmts=${outfile}_scale_in_fmts
    scale_out_fmts=${outfile}_scale_out_fmts
    in_fmts=${outfile}_in_fmts

    # exclude pixel formats which are not supported as input
    $showfiltfmts scale | awk -F '[ \r]' '/^INPUT/{ fmt=substr($3, 5); print fmt }' | sort >$scale_in_fmts
    $showfiltfmts scale | awk -F '[ \r]' '/^OUTPUT/{ fmt=substr($3, 5); print fmt }' | sort >$scale_out_fmts
    comm -12 $scale_in_fmts $scale_out_fmts >$scale_exclude_fmts

    $showfiltfmts $filter | awk -F '[ \r]' '/^INPUT/{ fmt=substr($3, 5); print fmt }' | sort >$in_fmts
    pix_fmts=$(comm -12 $scale_exclude_fmts $in_fmts)

    outertest=$test
    for pix_fmt in $pix_fmts; do
        test=$pix_fmt
        video_filter "${prefilter_chain}scale,format=$pix_fmt,$filter=$filter_args" -pix_fmt $pix_fmt -frames:v $nframes || return
    done

    rm $in_fmts $scale_in_fmts $scale_out_fmts $scale_exclude_fmts
    test=$outertest
}

gapless(){
    sample=$(target_path $1)
    extra_args=$2

    decfile1="${outdir}/${test}.out-1"
    decfile2="${outdir}/${test}.out-2"
    decfile3="${outdir}/${test}.out-3"
    cleanfiles="$cleanfiles $decfile1 $decfile2 $decfile3"

    # test packet data
    ffmpeg -auto_conversion_filters $extra_args -i "$sample" \
           -bitexact -c:a copy -f framecrc -y $(target_path $decfile1) || return
    do_md5sum $decfile1
    # test decoded (and cut) data
    ffmpeg -auto_conversion_filters $extra_args -i "$sample" -bitexact -f wav md5: || return
    # the same as above again, with seeking to the start
    ffmpeg -auto_conversion_filters $extra_args -ss 0 -seek_timestamp 1 -i "$sample" \
           -bitexact -c:a copy -f framecrc -y $(target_path $decfile2) || return
    do_md5sum $decfile2
    ffmpeg -auto_conversion_filters $extra_args -ss 0 -seek_timestamp 1 -i "$sample" \
           -bitexact -f wav md5: || return
    # test packet data, with seeking to a specific position
    ffmpeg -auto_conversion_filters $extra_args -ss 5 -seek_timestamp 1 -i "$sample" \
           -bitexact -c:a copy -f framecrc -y $(target_path $decfile3) || return
    do_md5sum $decfile3
}

gaplessenc(){
    sample=$(target_path $1)
    format=$2
    codec=$3

    file1="${outdir}/${test}.out-1"
    cleanfiles="$cleanfiles $file1"

    # test data after reencoding
    ffmpeg -i "$sample" -bitexact -map 0:a -c:a $codec -af aresample \
           -f $format -y "$(target_path "$file1")" || return
    probegaplessinfo "$(target_path "$file1")"
}

audio_match(){
    sample=$(target_path $1)
    trefile=$2
    extra_args=$3

    decfile="${outdir}/${test}.wav"
    cleanfiles="$cleanfiles $decfile"

    ffmpeg -auto_conversion_filters -i "$sample" -bitexact $extra_args -y $(target_path $decfile) || return
    tests/audiomatch${HOSTEXECSUF} $decfile $trefile
}

concat(){
    template=$1
    sample=$2
    mode=$3
    extra_args=$4

    concatfile="${outdir}/${test}.ffconcat"
    packetfile="${outdir}/${test}.ffprobe"
    cleanfiles="$cleanfiles $concatfile $packetfile"

    awk "{gsub(/%SRCFILE%/, \"$sample\"); print}" $template > $concatfile

    if [ "$mode" = "md5" ]; then
        run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads -show_streams -show_packets -safe 0 $extra_args $(target_path $concatfile) | tr -d '\r' > $packetfile
        do_md5sum $packetfile
    else
        run ffprobe${PROGSUF}${EXECSUF} -bitexact -threads $threads -show_streams -show_packets -of compact=p=0:nk=1 -safe 0 $extra_args $(target_path $concatfile)
    fi
}

seek_concat(){
    template=$1
    sample=$2
    shift 2

    concatfile="${outdir}/${test}.ffconcat"
    cleanfiles="$cleanfiles $concatfile"

    awk "{gsub(/%SRCFILE%/, \"$sample\"); print}" $template > $concatfile
    run libavformat/tests/seek${EXECSUF} $(target_path $concatfile) -safe 0 "$@"
}

seek_staggered(){
    sample=$1
    offset=$2
    shift 2

    file="${outdir}/${test}.mov"
    cleanfiles="$cleanfiles $file"

    ffmpeg -i $sample -itsoffset $offset -i $sample -map 0:a -map 1:a -c copy \
        -fflags +bitexact -f mov -y $(target_path $file) || return
    run libavformat/tests/seek${EXECSUF} $(target_path $file) "$@"
}

venc_data(){
    file=$1
    stream=$2
    frames=$3
    run tools/venc_data_dump${EXECSUF} ${file} ${stream} ${frames} ${threads} ${thread_type}
}

generic_tags(){
    src_fmt="$1"
    srcfile="$2"
    enc_fmt="$3"
    enc_codec="$4"
    extra_args="${5:-}"
    transcode "$src_fmt" "$srcfile" "$enc_fmt" \
        "-c:a $enc_codec $extra_args" \
        "-c copy" \
        "-show_entries format_tags"
}

null(){
    :
}

# Disable globbing: command arguments may contain globbing characters and
# must be kept verbatim
set -f

exec 3>&2
eval $command >"$outfile" 2>$errfile
err=$?

if [ $err -gt 128 ]; then
    sig=$(kill -l $err 2>/dev/null)
    test "${sig}" = "${sig%[!A-Za-z]*}" || unset sig
fi

if test -e "$ref" || test $cmp = "oneline" || test $cmp = "null" || test $cmp = "grep" ; then
    case $cmp in
        diff)   diff -u -b "$ref" "$outfile"            >$cmpfile ;;
        rawdiff)diff -u    "$ref" "$outfile"            >$cmpfile ;;
        oneoff) oneoff     "$ref" "$outfile"            >$cmpfile ;;
        stddev) stddev     "$ref" "$outfile"            >$cmpfile ;;
        oneline)oneline    "$ref" "$outfile"            >$cmpfile ;;
        grep)   grep       "$ref" "$errfile"            >$cmpfile ;;
        null)   cat               "$outfile"            >$cmpfile ;;
    esac
    cmperr=$?
    test $err = 0 && err=$cmperr
    if [ "$report_type" = "ignore" ]; then
        test $err = 0 || echo "IGNORE\t${test}" && err=0 && unset sig
    else
        test $err = 0 || cat $cmpfile
    fi
else
    echo "reference file '$ref' not found"
    err=1
fi

if [ $err -eq 0 ] && test $report_type = "standard" ; then
    unset cmpo erro
else
    echo "threads=$threads" >> "$errfile"
    cmpo="$($base64 <$cmpfile)"
    erro="$($base64 <$errfile)"
fi
echo "${test}:${sig:-$err}:$cmpo:$erro" >$repfile

if test $err != 0 && test $gen != "no" && test "${ref#tests/data/}" = "$ref" ; then
    echo "GEN     $ref"
    cp -f "$outfile" "$ref"
    err=$?
fi

if test $err = 0; then
    if test $keep -lt 2; then
        set +f
        rm -f "$outfile" "$errfile" "$cmpfile" $cleanfiles
    fi
elif test $gen = "no"; then
    echo "Test $test failed. Look at $errfile for details."
    test "${V:-0}" -gt 0 && cat $errfile
else
    echo "Updating reference failed, possibly no output file was generated."
fi
exit $err
