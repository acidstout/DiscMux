#!/bin/bash
# Builds a minimal FFmpeg for DiscMux into deps/ffmpeg (shared DLLs).
# Run from an MSYS2 UCRT64 shell, or via: .\build.ps1 -FFmpeg
# The raw demuxers (mpegvideo, h264, ac3, ...) are needed too: the PS/TS
# demuxers identify streams without a type by probing them with those.
# extract_extradata: avformat_find_stream_info takes the H.264/HEVC/VC-1
# parameter sets with it; without them the Matroska header fails.
# Only what DiscMux uses: read MPEG-PS (DVD) / MPEG-TS (Blu-ray), probe the
# streams, write Matroska, convert disc LPCM to PCM. No network, no
# encoders other than PCM, no external libraries.
set -e
cd "$(dirname "$0")"
VER=9.1
PREFIX="$PWD/ffmpeg"

[ -d "ffmpeg-$VER" ] || tar xf "ffmpeg-$VER.tar.xz"
cd "ffmpeg-$VER"

./configure \
  --prefix="$PREFIX" \
  --target-os=mingw32 --arch=x86_64 \
  --enable-shared --disable-static \
  --disable-everything --disable-autodetect \
  --disable-programs --disable-doc --disable-network \
  --disable-avdevice --disable-avfilter --disable-swscale --disable-swresample \
  --enable-w32threads \
  --enable-protocol=file \
  --enable-demuxer=mpegps,mpegts \
  --enable-demuxer=mpegvideo,h264,hevc,vc1,ac3,eac3,dts,mp3,truehd,mlp \
  --enable-muxer=matroska \
  --enable-parser=mpegvideo,h264,hevc,vc1,ac3,dca,mlp,mpegaudio,dvdsub,dvd_nav \
  --enable-decoder=mpeg1video,mpeg2video,h264,hevc,vc1,ac3,eac3,dca,truehd,mlp,mp1,mp2,mp3,pcm_bluray,pcm_dvd,dvdsub,pgssub \
  --enable-encoder=pcm_s16le,pcm_s24le \
  --enable-bsf=extract_extradata

make -j"$(nproc)"
make install
echo "FFmpeg $VER -> $PREFIX"
