/*
 * Copyright (c) 2024 Alessandro Astone
 * Copyright (c) 2024-2025 Matthias Klumpp <matthias@tenstral.net>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the license, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <filesystem>
#include <fstream>
#include <memory>
#include <apt-pkg/configuration.h>
#include <apt-pkg/error.h>
#include <apt-pkg/init.h>
#include <apt-pkg/pkgsystem.h>
#include <apt-pkg/sourcelist.h>
#include <apt-pkg/strutl.h>

#include "apt-cache-file.h"
#include "apt-job.h"
#include "apt-repo-install.h"
#include "deb822.h"
#include "deb-file.h"
#include "apt-sourceslist.h"
#include "apt-utils.h"
#include "gst-matcher.h"

namespace fs = std::filesystem;

static std::string testdata_dir = "";

const char *gst_plugins_bad_pkg = R"(Package: gstreamer1.0-plugins-bad
Architecture: amd64
Version: 1.24.8-2ubuntu1
Multi-Arch: same
Priority: extra
Section: universe/libs
Source: gst-plugins-bad1.0
Origin: Ubuntu
Maintainer: Ubuntu Developers <ubuntu-devel-discuss@lists.ubuntu.com>
Original-Maintainer: Maintainers of GStreamer packages <gst-plugins-bad1.0@packages.debian.org>
Bugs: https://bugs.launchpad.net/ubuntu/+filebug
Installed-Size: 11020
Provides: gstreamer1.0-audiosink, gstreamer1.0-audiosource, gstreamer1.0-plugins-bad-faad, gstreamer1.0-plugins-bad-videoparsers, gstreamer1.0-videosink, gstreamer1.0-videosource, gstreamer1.0-visualization
Depends: gstreamer1.0-plugins-base (>= 1.24.0), gstreamer1.0-plugins-good (>= 1.24.0), libgstreamer-plugins-bad1.0-0 (= 1.24.8-2ubuntu1), libaom3 (>= 3.2.0), libass9 (>= 1:0.13.6), libavtp0 (>= 0.2.0), libbs2b0 (>= 3.1.0+dfsg), libbz2-1.0, libc6 (>= 2.38), libcairo2 (>= 1.6.0), libchromaprint1 (>= 1.3.2), libcurl3t64-gnutls (>= 7.55.0), libdc1394-25 (>= 2.2.6), libdca0 (>= 0.0.5), libde265-0 (>= 0.9), libdirectfb-1.7-7t64 (>= 1.7.7), libdrm2 (>= 2.4.98), libdvdnav4 (>= 4.1.3), libdvdread8t64 (>= 4.1.3), libfaad2 (>= 2.7), libflite1 (>= 1.4-release-9~), libfluidsynth3 (>= 2.2.0), libfreeaptx0 (>= 0.1.1), libgcc-s1 (>= 3.3.1), libglib2.0-0t64 (>= 2.80.0), libgme0 (>= 0.6.0), libgsm1 (>= 1.0.18), libgstreamer-gl1.0-0 (>= 1.24.0), libgstreamer-plugins-base1.0-0 (>= 1.24.0), libgstreamer-plugins-good1.0-0 (>= 1.24.7), libgstreamer1.0-0 (>= 1.24.0), libgtk-3-0t64 (>= 3.15.0), libgudev-1.0-0 (>= 146), libimath-3-1-29t64 (>= 3.1.11), libjson-glib-1.0-0 (>= 1.5.2), liblc3-1 (>= 1.0.1), liblcms2-2 (>= 2.7), libldacbt-enc2 (>= 2.0.2), liblilv-0-0 (>= 0.22), liblrdf0 (>= 0.4.0-1.2), libltc11 (>= 1.2.0), libmjpegutils-2.1-0t64 (>= 1:2.1.0+debian), libmodplug1 (>= 1:0.8.8.5), libmpcdec6 (>= 1:0.1~r435), libmpeg2encpp-2.1-0t64 (>= 1:2.1.0+debian), libmplex2-2.1-0t64 (>= 1:2.1.0+debian), libneon27t64, libnettle8t64 (>= 3), libopenal1 (>= 1:1.14), libopenexr-3-1-30 (>= 3.1.5), libopenh264-7 (>= 2.4.1+dfsg), libopenjp2-7 (>= 2.2.0), libopenmpt0t64 (>= 0.5.10), libopenni2-0 (>= 2.2.0.33+dfsg), libopus0 (>= 1.1), liborc-0.4-0t64 (>= 1:0.4.34), libpango-1.0-0 (>= 1.22.0), libpangocairo-1.0-0 (>= 1.22), libqrencode4 (>= 3.2.0), librsvg2-2 (>= 2.36.2), librtmp1 (>= 2.3), libsbc1 (>= 2.0), libsndfile1 (>= 1.0.20), libsoundtouch1 (>= 2.0.0), libspandsp2t64 (>= 0.0.6~pre18), libsrt1.5-gnutls (>= 1.5.3), libsrtp2-1 (>= 2.0.0+20170516), libssl3t64 (>= 3.0.0), libstdc++6 (>= 13.1), libsvtav1enc2 (>= 2.1.0+dfsg), libusb-1.0-0 (>= 2:1.0.8), libva2 (>= 2.2.0), libvo-aacenc0 (>= 0.1.3), libvo-amrwbenc0 (>= 0.1.3), libvulkan1 (>= 1.2.131.2), libwayland-client0 (>= 1.20.0), libwebp7 (>= 1.4.0), libwebpmux3 (>= 1.4.0), libwebrtc-audio-processing-1-3 (>= 1.3), libwildmidi2 (>= 0.2.3), libx11-6, libx265-209 (>= 3.6), libxml2 (>= 2.9.0), libzbar0t64 (>= 0.10), libzvbi0t64 (>= 0.2.35), libzxing3 (>= 2.2.1)
Suggests: frei0r-plugins
Conflicts: gstreamer1.0-plugins-bad-faad (<< 1.11.91-1ubuntu1), gstreamer1.0-plugins-bad-videoparsers (<< 1.11.91-1ubuntu1)
Breaks: gstreamer1.0-plugins-base (<< 0.11.94), gstreamer1.0-plugins-good (<< 1.1.2)
Replaces: gstreamer1.0-plugins-bad-faad (<< 1.11.91-1ubuntu1), gstreamer1.0-plugins-bad-videoparsers (<< 1.11.91-1ubuntu1), gstreamer1.0-plugins-base (<< 0.11.94), gstreamer1.0-plugins-good (<< 1.1.2)
Filename: pool/universe/g/gst-plugins-bad1.0/gstreamer1.0-plugins-bad_1.24.8-2ubuntu1_amd64.deb
Size: 3042084
MD5sum: 6ce2fdec6c7ddc9077d8580a19e19b2c
SHA1: 979c1d9ffd177d92124e43325f2d1fdf9fc110d1
SHA256: c4038572cd32da9e8e5d5e4f0949accc9cc15a3fabe1b8ef6573dba47e2ea524
SHA512: 6689c1da1a6b399742e71874f625f1794ebc0ce6e3cb1a57e78fb881fa8794f22dab6e363907805c4bd9eba9a0d6afcb82520f066a1a8b105c740467e067684b
Homepage: https://gstreamer.freedesktop.org
Description: GStreamer plugins from the "bad" set
Task: ubuntustudio-desktop, ubuntukylin-desktop, ubuntukylin-desktop, ubuntukylin-desktop-minimal, ubuntu-budgie-desktop, ubuntu-budgie-desktop-raspi, ubuntu-unity-desktop, ubuntucinnamon-desktop-minimal, ubuntucinnamon-desktop
Gstreamer-Decoders: application/dash+xml; application/mxf; application/vnd.ms-sstr+xml; application/x-hls; application/x-yuv4mpeg, y4mversion=(int)2; audio/midi; audio/mpeg, mpegversion=(int)4, stream-format=(string){ raw, adts }; audio/mpeg, mpegversion=(int)2; audio/ms-gsm; audio/riff-midi; audio/x-adpcm, layout=(string){ microsoft, dvi }; audio/x-aiff; audio/x-ay; audio/x-dts; audio/x-gbs; audio/x-gsm; audio/x-gym; audio/x-hes; audio/x-ircam; audio/x-it; audio/x-kss; audio/x-midi-event; audio/x-mod; audio/x-musepack, streamversion=(int){ 7, 8 }; audio/x-nist; audio/x-nsf; audio/x-paris; audio/x-private1-dts; audio/x-rf64; audio/x-s3m; audio/x-sap; audio/x-sbc, parsed=(boolean)true; audio/x-sds; audio/x-siren, dct-length=(int)320; audio/x-spc; audio/x-stm; audio/x-svx; audio/x-vgm; audio/x-voc; audio/x-w64; audio/x-xi; audio/x-xm; image/jp2; image/png; image/svg; image/svg+xml; image/webp; image/x-exr; image/x-j2c; image/x-jpc; image/x-jpc-striped; image/x-portable-anymap; image/x-portable-bitmap; image/x-portable-graymap; image/x-portable-pixmap; video/mpeg, mpegversion=(int){ 1, 2 }, systemstream=(boolean){ true, false }; video/mpeg, mpegversion=(int)4, systemstream=(boolean)false; video/mpegts, systemstream=(boolean)true; video/x-av1; video/x-cdxa; video/x-divx, divxversion=(int)[ 4, 5 ]; video/x-h263, variant=(string)itu; video/x-h264; video/x-h265; video/x-ivf; video/x-vmnc, version=(int)1; video/x-vp8, codec-alpha=(boolean)true; video/x-vp9
Gstreamer-Elements: a2dpsink, accurip, adpcmdec, adpcmenc, aesdec, aesenc, aiffmux, aiffparse, alphacombine, asfmux, asfparse, assrender, atscmux, audiobuffersplit, audiochannelmix, audiolatency, audiomixmatrix, audioparse, audiosegmentclip, autoconvert, autodeinterlace, autovideoconvert, autovideoflip, av12json, av1dec, av1enc, av1parse, avdtpsink, avdtpsrc, avtpaafdepay, avtpaafpay, avtpcrfcheck, avtpcrfsync, avtpcvfdepay, avtpcvfpay, avtprvfdepay, avtprvfpay, avtpsink, avtpsrc, avwait, bayer2rgb, bpmdetect, bs2b, bulge, burn, bz2dec, bz2enc, cc708overlay, cccombiner, ccconverter, ccextractor, cea608mux, checksumsink, chopmydata, chromahold, chromaprint, chromium, circle, clockselect, codecalphademux, coloreffects, combdetect, compare, curlfilesink, curlftpsink, curlhttpsink, curlhttpsrc, curlsftpsink, curlsmtpsink, dashdemux, dashsink, dc1394src, debugqroverlay, debugspy, decklinkaudiosink, decklinkaudiosrc, decklinkvideosink, decklinkvideosrc, dfbvideosink, diffuse, dilate, diracparse, dodge, dtlsdec, dtlsenc, dtlssrtpdec, dtlssrtpdemux, dtlssrtpenc, dtmfdetect, dtsdec, dvbbasebin, dvbsrc, dvbsubenc, dvbsuboverlay, dvdspu, errorignore, exclusion, faad, faceoverlay, fakeaudiosink, fakevideosink, fbdevsink, festival, fieldanalysis, fisheye, flitetestsrc, fluiddec, fpsdisplaysink, freeverb, gaussianblur, gdpdepay, gdppay, gmedec, gsmdec, gsmenc, gtkwaylandsink, h263parse, h2642json, h264parse, h264timestamper, h2652json, h265parse, h265timestamper, hlsdemux, hlssink, hlssink2, id3mux, insertbin, interaudiosink, interaudiosrc, interlace, intersubsink, intersubsrc, intervideosink, intervideosrc, ipcpipelinesink, ipcpipelinesrc, ipcslavepipeline, irtspparse, ivfparse, ivtc, jp2kdecimator, jpeg2000parse, kaleidoscope, kmssink, ladspa-amp-so-amp-mono, ladspa-amp-so-amp-stereo, ladspa-delay-so-delay-5s, ladspa-filter-so-hpf, ladspa-filter-so-lpf, ladspa-sine-so-sine-faaa, ladspa-sine-so-sine-faac, ladspa-sine-so-sine-fcaa, ladspasrc-noise-so-noise-white, ladspasrc-sine-so-sine-fcac, lc3dec, lc3enc, lcms, ldacenc, libde265dec, line21decoder, line21encoder, marble, midiparse, mirror, modplug, mpeg2enc, mpeg4videoparse, mpegpsdemux, mpegpsmux, mpegtsmux, mpegvideoparse, mplex, msesrc, mssdemux, musepackdec, mxfdemux, mxfmux, neonhttpsrc, netsim, objectdetectionoverlay, openalsink, openalsrc, openaptxdec, openaptxenc, openexrdec, openh264dec, openh264enc, openjpegdec, openjpegenc, openmptdec, openni2src, opusparse, pcapparse, perspective, pinch, pitch, pngparse, pnmdec, pnmenc, proxysink, proxysrc, qroverlay, removesilence, rfbsrc, rgb2bayer, ristrtpdeext, ristrtpext, ristrtxreceive, ristrtxsend, ristsink, ristsrc, rotate, roundrobin, rsndvdbin, rsvgdec, rsvgoverlay, rtmp2sink, rtmp2src, rtmpsink, rtmpsrc, rtpasfpay, rtponvifparse, rtponviftimestamp, rtpsink, rtpsrc, sbcdec, sbcenc, scenechange, sctpdec, sctpenc, sdpdemux, sdpsrc, sfdec, shmsink, shmsrc, simplevideomark, simplevideomarkdetect, sirendec, sirenenc, smooth, solarize, spacescope, spanplc, spectrascope, speed, sphere, square, srtclientsink, srtclientsrc, srtenc, srtpdec, srtpenc, srtserversink, srtserversrc, srtsink, srtsrc, stretch, svtav1enc, switchbin, synaescope, teletextdec, testsrcbin, timecodestamper, tonegeneratesrc, transcodebin, tsdemux, tsparse, ttmlparse, ttmlrender, tunnel, twirl, unixfdsink, unixfdsrc, uritranscodebin, uvch264mjpgdemux, uvch264src, uvcsink, vc1parse, videoanalyse, videocodectestsink, videodiff, videoframe-audiolevel, videoparse, videosegmentclip, vmncdec, voaacenc, voamrwbenc, vp82json, vp8alphadecodebin, vp9alphadecodebin, vp9parse, vulkancolorconvert, vulkandownload, vulkanh264dec, vulkanh265dec, vulkanimageidentity, vulkanoverlaycompositor, vulkanshaderspv, vulkansink, vulkanupload, vulkanviewconvert, watchdog, waterripple, wavescope, waylandsink, webpdec, webpenc, webrtcbin, webrtcdsp, webrtcechoprobe, webvttenc, wildmididec, x265enc, y4mdec, zbar, zebrastripe, zxing
Gstreamer-Encoders: application/mxf; application/x-bzip; application/x-dtls; application/x-gdp; application/x-rtp, media=(string){ audio, video, application }, encoding-name=(string)X-ASF-PF; application/x-sctp; application/x-subtitle; application/x-subtitle-vtt; audio/AMR-WB; audio/aptx; audio/aptx-hd; audio/mpeg, mpegversion=(int)4, stream-format=(string){ adts, raw }, base-profile=(string)lc; audio/x-adpcm, layout=(string)dvi; audio/x-aiff; audio/x-gsm; audio/x-lc3, frame-bytes=(int)[ 20, 400 ], frame-duration-us=(int){ 10000, 7500 }, framed=(boolean)true; audio/x-ldac, channel-mode=(string){ mono, dual, stereo }; audio/x-sbc, channel-mode=(string){ mono, dual, stereo, joint }, blocks=(int){ 4, 8, 12, 16 }, subbands=(int){ 4, 8 }, allocation-method=(string){ snr, loudness }, bitpool=(int)[ 2, 64 ]; audio/x-siren, dct-length=(int)320; image/jp2; image/webp; image/x-j2c, num-components=(int)[ 1, 4 ], sampling=(string){ RGB, BGR, RGBA, BGRA, YCbCr-4:4:4, YCbCr-4:2:2, YCbCr-4:2:0, YCbCr-4:1:1, YCbCr-4:1:0, GRAYSCALE, YCbCrA-4:4:4:4 }, colorspace=(string){ sRGB, sYUV, GRAY }; image/x-jpc, num-components=(int)[ 1, 4 ], num-stripes=(int)[ 1, 2147483647 ], alignment=(string){ frame, stripe }, sampling=(string){ RGB, BGR, RGBA, BGRA, YCbCr-4:4:4, YCbCr-4:2:2, YCbCr-4:2:0, YCbCr-4:1:1, YCbCr-4:1:0, GRAYSCALE, YCbCrA-4:4:4:4 }, colorspace=(string){ sRGB, sYUV, GRAY }; image/x-jpc-striped, num-components=(int)[ 1, 4 ], sampling=(string){ RGB, BGR, RGBA, BGRA, YCbCr-4:4:4, YCbCr-4:2:2, YCbCr-4:2:0, YCbCr-4:1:1, YCbCr-4:1:0, GRAYSCALE, YCbCrA-4:4:4:4 }, colorspace=(string){ sRGB, sYUV, GRAY }, num-stripes=(int)[ 2, 2147483647 ], stripe-height=(int)[ 1, 2147483647 ]; image/x-portable-anymap; image/x-portable-bitmap; image/x-portable-graymap; image/x-portable-pixmap; video/mpeg, systemstream=(boolean)false, mpegversion=(int){ 1, 2 }; video/mpeg, systemstream=(boolean)true; video/mpegts, systemstream=(boolean)true, packetsize=(int){ 192, 188 }; video/x-av1, stream-format=(string)obu-stream, alignment=(string)tu; video/x-h264, stream-format=(string)byte-stream, alignment=(string)au, profile=(string){ constrained-baseline, baseline, main, constrained-high, high }; video/x-h265, stream-format=(string)byte-stream, alignment=(string)au, profile=(string){ main, main-still-picture, main-intra, main-444, main-444-intra, main-444-still-picture, main-10, main-10-intra, main-422-10, main-422-10-intra, main-444-10, main-444-10-intra, main-12, main-12-intra, main-422-12, main-422-12-intra, main-444-12, main-444-12-intra }; video/x-ms-asf, parsed=(boolean)true
Gstreamer-Uri-Sinks: rtmfp, rtmp, rtmpe, rtmps, rtmpt, rtmpte, rtmpts, rtp, srt
Gstreamer-Uri-Sources: dvb, dvd, http, https, mse, rfb, rist, rtmfp, rtmp, rtmpe, rtmps, rtmpt, rtmpte, rtmpts, rtp, sdp, srt, testbin
Gstreamer-Version: 1.24
Description-md5: 96aaaad9b842ce9ddb51b002cc05eca0
)";

const char *gst_plugins_ugly_pkg = R"(
Package: gstreamer1.0-plugins-ugly
Architecture: amd64
Version: 1.24.8-1
Multi-Arch: same
Priority: optional
Section: universe/libs
Source: gst-plugins-ugly1.0
Origin: Ubuntu
Maintainer: Ubuntu Developers <ubuntu-devel-discuss@lists.ubuntu.com>
Original-Maintainer: Maintainers of GStreamer packages <gst-plugins-ugly1.0@packages.debian.org>
Bugs: https://bugs.launchpad.net/ubuntu/+filebug
Installed-Size: 762
Depends: liba52-0.7.4 (>= 0.7.4), libc6 (>= 2.14), libcdio19t64 (>= 2.1.0), libdvdread8t64 (>= 4.1.3), libgcc-s1 (>= 3.3.1), libglib2.0-0t64 (>= 2.80.0), libgstreamer-plugins-base1.0-0 (>= 1.24.0), libgstreamer1.0-0 (>= 1.24.0), libmpeg2-4 (>= 0.5.1), liborc-0.4-0t64 (>= 1:0.4.34), libsidplay1v5, libstdc++6 (>= 5), libx264-164 (>= 2:0.164.3108+git31e19f9)
Filename: pool/universe/g/gst-plugins-ugly1.0/gstreamer1.0-plugins-ugly_1.24.8-1_amd64.deb
Size: 189710
MD5sum: 89b6e8f329891e6dcebbd6a39677223e
SHA1: 7b6976a3c521ca35d85e63fe8087ac06a052f2db
SHA256: c2ab817c21a54209c706c94b2bbc9116f26f0ba3f2816c6425b2c507f542aa18
SHA512: d93e976c6e328c0e6e4fd52ed91425b548f3a164dcb11a3ab8da041847b4e0375ff682178f4801d674c938acdf46dd6ab41d99b903f1d4fef52c451493c51d05
Homepage: https://gstreamer.freedesktop.org
Description: GStreamer plugins from the "ugly" set
Task: ubuntu-budgie-desktop-minimal, ubuntu-budgie-desktop, ubuntu-budgie-desktop-raspi, ubuntu-unity-desktop, ubuntucinnamon-desktop-minimal, ubuntucinnamon-desktop, ubuntucinnamon-desktop, ubuntucinnamon-desktop-raspi
Gstreamer-Decoders: application/vnd.rn-realmedia; application/x-pn-realaudio; application/x-rtp, media=(string){ application, video, audio }, payload=(int)[ 96, 127 ], encoding-name=(string)X-ASF-PF; audio/ac3; audio/x-ac3; audio/x-lpcm; audio/x-private-ts-lpcm; audio/x-private1-ac3; audio/x-private1-lpcm; audio/x-private2-lpcm; audio/x-sid; video/mpeg, mpegversion=(int)[ 1, 2 ], systemstream=(boolean)false; video/x-ms-asf
Gstreamer-Elements: a52dec, asfdemux, cdiocddasrc, dvdlpcmdec, dvdreadsrc, dvdsubdec, dvdsubparse, mpeg2dec, rademux, rmdemux, rtpasfdepay, rtspwms, siddec, x264enc
Gstreamer-Encoders: video/x-h264, stream-format=(string){ avc, byte-stream }, alignment=(string)au, profile=(string){ high-4:4:4, high-4:2:2, high-10, high, main, baseline, constrained-baseline, high-4:4:4-intra, high-4:2:2-intra, high-10-intra }
Gstreamer-Uri-Sources: cdda, dvd
Gstreamer-Version: 1.24
Description-md5: c036226562f55540aad2e51fbde63d54
)";

static GStrv codec_strv(const char *codec)
{
    g_autoptr(GStrvBuilder) builder = g_strv_builder_new();
    g_strv_builder_add(builder, codec);
    return g_strv_builder_end(builder);
}

static void apt_test_gst_matcher_bad_codec(void)
{
    {
        GstMatcher matcher(codec_strv("foobar()"));
        g_assert_false(matcher.hasMatches());
    }

    {
        GstMatcher matcher(codec_strv("foobar()()(64bit)"));
        g_assert_false(matcher.hasMatches());
    }
}

static void apt_test_gst_matcher_with_caps(void)
{
    {
        /* Matches native architecture only */
        GstMatcher matcher(codec_strv("gstreamer1(decoder-audio/mpeg)(mpegversion=4)()(64bit)"));
        g_assert_true(matcher.hasMatches());

        g_assert_true(matcher.matches(gst_plugins_bad_pkg, TRUE /* native */));
        g_assert_false(matcher.matches(gst_plugins_bad_pkg, FALSE /* native */));
    }

    {
        /* Matches any architectures */
        GstMatcher matcher(codec_strv("gstreamer1(decoder-audio/mpeg)(mpegversion=4)"));
        g_assert_true(matcher.hasMatches());

        g_assert_true(matcher.matches(gst_plugins_bad_pkg, TRUE /* native */));
        g_assert_true(matcher.matches(gst_plugins_bad_pkg, FALSE /* native */));
    }

    {
        /* Matches the right package only */
        GstMatcher matcher(codec_strv("gstreamer1(decoder-audio/mpeg)(mpegversion=4)"));
        g_assert_true(matcher.hasMatches());

        g_assert_true(matcher.matches(gst_plugins_bad_pkg, TRUE /* native */));
        g_assert_false(matcher.matches(gst_plugins_ugly_pkg, TRUE /* native */));
        g_assert_false(matcher.matches("", TRUE /* native */));
    }
}

static void apt_test_gst_matcher_without_caps(void)
{
    {
        /* Matches native architecture only */
        GstMatcher matcher(codec_strv("gstreamer1(decoder-video/x-h265)()(64bit)"));
        g_assert_true(matcher.hasMatches());

        g_assert_true(matcher.matches(gst_plugins_bad_pkg, TRUE /* native */));
        g_assert_false(matcher.matches(gst_plugins_bad_pkg, FALSE /* native */));
    }

    {
        /* Matches any architectures */
        GstMatcher matcher(codec_strv("gstreamer1(decoder-video/x-h265)"));
        g_assert_true(matcher.hasMatches());

        g_assert_true(matcher.matches(gst_plugins_bad_pkg, TRUE /* native */));
        g_assert_true(matcher.matches(gst_plugins_bad_pkg, FALSE /* native */));
    }

    {
        /* Matches the right package only */
        GstMatcher matcher(codec_strv("gstreamer1(decoder-video/x-h265)"));
        g_assert_true(matcher.hasMatches());

        g_assert_true(matcher.matches(gst_plugins_bad_pkg, TRUE /* native */));
        g_assert_false(matcher.matches(gst_plugins_ugly_pkg, TRUE /* native */));
        g_assert_false(matcher.matches("", TRUE /* native */));
    }
}

static void apt_test_gst_matcher_bad_caps(void)
{
    {
        GstMatcher matcher(codec_strv("gstreamer1(decoder-audio/mpeg)(mpegversion=5)()(64bit)"));
        g_assert_true(matcher.hasMatches());

        g_assert_false(matcher.matches(gst_plugins_bad_pkg, TRUE /* native */));
    }

    {
        GstMatcher matcher(codec_strv("gstreamer1(decoder-audio/mpeg)(mpegversion=5)"));
        g_assert_true(matcher.hasMatches());

        g_assert_false(matcher.matches(gst_plugins_bad_pkg, TRUE /* native */));
    }
}

static void apt_test_deb822(void)
{
    const std::string input = R"(# Comment
Package: testpkg
Version: 1.0
# Intermediate comment
Description: This is a test
 for multiline
 field.

# Another comment

Package: packagekit
Version: 1.4
)";

    const std::string expectedOutputModify = R"(# Comment
Package: testpkg
Version: 2.0.0
# Intermediate comment
Description: This is a test
 for multiline
 field.
NewField: hello
 world

# Another comment

Package: packagekit
Version: 1.4
AnotherNewField: Yay: Hurray!
)";

    const std::string expectedOutputDelete = R"(# Another comment

Package: packagekit
Version: 1.4
AnotherNewField: Yay: Hurray!
)";

    const std::string expectedOutputDuplicate = R"(# Another comment

Package: packagekit
Version: 1.4
AnotherNewField: Yay: Hurray!

Package: packagekit
Version: 1.6
AnotherNewField: Yay: Hurray!
)";

    const std::string expectedOutputFieldDelete = R"(# Another comment

Version: 1.4
AnotherNewField: Yay: Hurray!

Package: packagekit
Version: 1.6
AnotherNewField: Yay: Hurray!
)";

    Deb822File deb;
    g_assert_true(deb.loadFromString(input));

    // read field
    auto version = deb.getFieldValue(0, "Version");
    g_assert_true(version.has_value());
    g_assert_cmpstr(version.value().c_str(), ==, "1.0");

    auto desc = deb.getFieldValue(0, "Description");
    g_assert_true(desc.has_value());
    g_assert_cmpstr(desc.value().c_str(), ==, "This is a test\n for multiline\n field.");

    auto value = deb.getFieldValue(1, "Package");
    g_assert_true(value.has_value());
    g_assert_cmpstr(value.value().c_str(), ==, "packagekit");

    // modify/add fields
    g_assert_true(deb.updateField(0, "Version", "2.0.0"));
    g_assert_true(deb.updateField(0, "NewField", "hello\nworld"));
    g_assert_true(deb.updateField(1, "AnotherNewField", "Yay: Hurray!"));

    // get modified fields
    auto newField = deb.getFieldValue(0, "NewField");
    g_assert_true(newField.has_value());
    g_assert_cmpstr(newField.value().c_str(), ==, "hello\nworld");
    newField = deb.getFieldValue(1, "AnotherNewField");
    g_assert_true(newField.has_value());
    g_assert_cmpstr(newField.value().c_str(), ==, "Yay: Hurray!");

    auto output = deb.toString();
    g_assert_cmpstr(output.c_str(), ==, expectedOutputModify.c_str());

    // test stanza deletion
    g_assert_cmpuint(deb.stanzaCount(), ==, 2);
    g_assert_true(deb.deleteStanza(0));
    g_assert_cmpuint(deb.stanzaCount(), ==, 1);

    output = deb.toString();
    g_assert_cmpstr(output.c_str(), ==, expectedOutputDelete.c_str());

    // test stanza duplication
    int newIndex = deb.duplicateStanza(0);
    g_assert_cmpint(newIndex, >=, 0);
    g_assert_true(deb.updateField(newIndex, "Version", "1.6"));
    output = deb.toString();
    g_assert_cmpstr(output.c_str(), ==, expectedOutputDuplicate.c_str());

    // test field deletion
    g_assert_true(deb.deleteField(0, "Package"));
    g_assert_false(deb.getFieldValue(0, "Package").has_value());
    output = deb.toString();
    g_assert_cmpstr(output.c_str(), ==, expectedOutputFieldDelete.c_str());
}

static bool _test_string_sets_equal(const std::set<std::string> &expected, const std::set<std::string> &testSet)
{
    if (expected == testSet)
        return true;

    g_test_message("Mismatch in sets:");

    for (const std::string &line : testSet) {
        if (expected.find(line) == expected.end())
            g_test_message("  Unexpected: %s", line.c_str());
    }

    for (const std::string &line : expected) {
        if (testSet.find(line) == testSet.end())
            g_test_message("  Missing:    %s", line.c_str());
    }

    return false;
}

static bool _test_sample_sources(const std::string &testSourcesDir)
{
    SourcesList sourcesList;
    g_assert_true(sourcesList.ReadSourceDir(testSourcesDir));

    const std::set<std::string> expectedSources = {
        testSourcesDir + "/debian.sources:deb:http://deb.debian.org/debian/:experimental:main,contrib,non-free | main contrib non-free | Debian Experimental (main contrib non-free) | disabled",
        testSourcesDir + "/debian.sources:deb:http://deb.debian.org/debian/:testing:main,contrib,non-free-firmware,non-free | main contrib non-free-firmware non-free | Debian Testing (main contrib non-free-firmware non-free) | enabled",
        testSourcesDir + "/debian.sources:deb-src:http://deb.debian.org/debian/:testing:main,contrib,non-free-firmware,non-free | main contrib non-free-firmware non-free | Debian Testing (main contrib non-free-firmware non-free) Sources | enabled",
        testSourcesDir + "/mozilla.list:deb:https://packages.mozilla.org/apt/:mozilla:main | main | packages.mozilla.org/apt - Mozilla (main) | enabled",
        testSourcesDir + "/mozilla.list:deb:https://packages.mozilla.org/apt/:mozilla-disabled:main | main | packages.mozilla.org/apt - Mozilla disabled (main) | disabled",
        testSourcesDir + "/ppa-1.sources:deb:https://ppa.launchpadcontent.net/ximion/syntalos/ubuntu/:resolute:main | main | Launchpad PPA: ximion/syntalos/ubuntu - Resolute (main) | enabled"
    };

    std::set<std::string> foundSources;
    for (const auto &sourceRecord : sourcesList.SourceRecords) {
        if (sourceRecord->Type & SourcesList::Comment)
            continue;

        std::string srcRecordStr = sourceRecord->repoId() + " | " + sourceRecord->joinedSections() + " | "
                                   + sourceRecord->niceName() + " | "
                                   + ((sourceRecord->Type & SourcesList::Disabled) ? "disabled" : "enabled");
        foundSources.insert(srcRecordStr);
    }

    // compare results
    return _test_string_sets_equal(expectedSources, foundSources);
}

static void apt_test_sources_read(void)
{
    std::string testSourcesDir = testdata_dir + "/sources";
    g_assert_true(_test_sample_sources(testSourcesDir));
}

static void apt_test_sources_write(void)
{
    std::string origSampleSourcesDir = testdata_dir + "/sources";
    std::string wtestSourcesDir = testdata_dir + "/sources.tmp";

    // create pristine directory to work in
    if (fs::exists(wtestSourcesDir) && fs::is_directory(wtestSourcesDir))
        fs::remove_all(wtestSourcesDir);
    fs::copy(origSampleSourcesDir, wtestSourcesDir, fs::copy_options::recursive);

    const std::set<std::string> expectedSourcesDisabled = {
        wtestSourcesDir + "/debian.sources:deb:http://deb.debian.org/debian/:experimental:main,contrib,non-free | main contrib non-free | Debian Experimental (main contrib non-free) | enabled",
        wtestSourcesDir + "/debian.sources:deb:http://deb.debian.org/debian/:testing:main,contrib,non-free-firmware,non-free | main contrib non-free-firmware non-free | Debian Testing (main contrib non-free-firmware non-free) | disabled",
        wtestSourcesDir + "/debian.sources:deb-src:http://deb.debian.org/debian/:testing:main,contrib,non-free-firmware,non-free | main contrib non-free-firmware non-free | Debian Testing (main contrib non-free-firmware non-free) Sources | enabled",
        wtestSourcesDir + "/mozilla.list:deb:https://packages.mozilla.org/apt/:mozilla:main | main | packages.mozilla.org/apt - Mozilla (main) | enabled",
        wtestSourcesDir + "/mozilla.list:deb:https://packages.mozilla.org/apt/:mozilla-disabled:main | main | packages.mozilla.org/apt - Mozilla disabled (main) | enabled",
        wtestSourcesDir + "/ppa-1.sources:deb:https://ppa.launchpadcontent.net/ximion/syntalos/ubuntu/:resolute:main | main | Launchpad PPA: ximion/syntalos/ubuntu - Resolute (main) | disabled"
    };

    // read data and write it back, ensure we do not change anything
    auto sourcesList = std::make_unique<SourcesList>();
    g_assert_true(sourcesList->ReadSourceDir(wtestSourcesDir));
    g_assert_true(sourcesList->UpdateSources());
    g_assert_true(_test_sample_sources(wtestSourcesDir));

    // enable/disable some stuff
    for (const auto &sourceRecord : sourcesList->SourceRecords) {
        if (sourceRecord->Type & SourcesList::Comment)
            continue;

        if (sourceRecord->niceName() == "Debian Testing (main contrib non-free-firmware non-free)")
            sourceRecord->Type |= SourcesList::Disabled;
        else if (sourceRecord->niceName() == "Debian Experimental (main contrib non-free)")
            sourceRecord->Type = sourceRecord->Type & ~SourcesList::Disabled;
        else if (sourceRecord->niceName() == "packages.mozilla.org/apt - Mozilla disabled (main)")
            sourceRecord->Type = sourceRecord->Type & ~SourcesList::Disabled;
        else if (sourceRecord->niceName() == "Launchpad PPA: ximion/syntalos/ubuntu - Resolute (main)")
            sourceRecord->Type |= SourcesList::Disabled;
    }
    g_assert_true(sourcesList->UpdateSources());

    // full reload
    sourcesList = std::make_unique<SourcesList>();
    g_assert_true(sourcesList->ReadSourceDir(wtestSourcesDir));

    std::set<std::string> foundSources;
    for (const auto &sourceRecord : sourcesList->SourceRecords) {
        if (sourceRecord->Type & SourcesList::Comment)
            continue;

        std::string srcRecordStr = sourceRecord->repoId() + " | " + sourceRecord->joinedSections() + " | "
                                   + sourceRecord->niceName() + " | "
                                   + ((sourceRecord->Type & SourcesList::Disabled) ? "disabled" : "enabled");
        foundSources.insert(srcRecordStr);
    }

    // compare results
    g_assert_true(_test_string_sets_equal(expectedSourcesDisabled, foundSources));

    // restore previous state
    for (const auto &sourceRecord : sourcesList->SourceRecords) {
        if (sourceRecord->Type & SourcesList::Comment)
            continue;

        if (sourceRecord->niceName() == "Debian Testing (main contrib non-free-firmware non-free)")
            sourceRecord->Type = sourceRecord->Type & ~SourcesList::Disabled;
        else if (sourceRecord->niceName() == "Debian Experimental (main contrib non-free)")
            sourceRecord->Type |= SourcesList::Disabled;
        else if (sourceRecord->niceName() == "packages.mozilla.org/apt - Mozilla disabled (main)")
            sourceRecord->Type |= SourcesList::Disabled;
        else if (sourceRecord->niceName() == "Launchpad PPA: ximion/syntalos/ubuntu - Resolute (main)")
            sourceRecord->Type = sourceRecord->Type & ~SourcesList::Disabled;
    }
    g_assert_true(sourcesList->UpdateSources());

    // check if state was restored
    g_assert_true(_test_sample_sources(wtestSourcesDir));

    // cleanup
    fs::remove_all(wtestSourcesDir);
}

static void apt_test_source_record_assign(void)
{
    // Build a SourceRecord with multiple Sections, then exercise
    // self-assignment and copy-assignment to ensure deep copies behave.
    SourcesList::SourceRecord rec;
    rec.Type = SourcesList::Deb;
    rec.VendorID = "vendor";
    rec.PrimaryURI = "https://example.invalid/debian";
    rec.Dist = "stable";
    rec.Comment = "comment";
    rec.SourceFile = "/etc/apt/sources.list.d/example.sources";
    rec.Sections = {"main", "contrib", "non-free"};

    // self-assignment must be a no-op; the indirection through a reference
    // avoids -Wself-assign-overloaded.
    SourcesList::SourceRecord &recRef = rec;
    rec = recRef;
    g_assert_cmpuint(rec.Sections.size(), ==, 3);
    g_assert_cmpstr(rec.Sections[0].c_str(), ==, "main");
    g_assert_cmpstr(rec.Sections[1].c_str(), ==, "contrib");
    g_assert_cmpstr(rec.Sections[2].c_str(), ==, "non-free");

    // copy into a target that already has Sections, ensuring the target's
    // previous Sections are replaced.
    SourcesList::SourceRecord target;
    target.Sections = {"old"};
    target = rec;
    g_assert_cmpuint(target.Sections.size(), ==, 3);
    g_assert_cmpstr(target.Sections[0].c_str(), ==, "main");
    g_assert_cmpstr(target.Sections[2].c_str(), ==, "non-free");
    g_assert_cmpstr(target.PrimaryURI.c_str(), ==, "https://example.invalid/debian");

    // empty source assignment leaves Sections empty
    SourcesList::SourceRecord empty;
    target = empty;
    g_assert_cmpuint(target.Sections.size(), ==, 0);
}

static void apt_test_changelog_date(void)
{
    // Test dates in the format of debian changelog
    // and the expected result in format ISO8601
    const std::set<std::pair<std::string, std::string>> testDatesSet = {
        {"Thu, 12 Sep 2024 22:51:37 +0200", "2024-09-12T22:51:37+02"},
        {"Sat, 29 Mar 2025 09:34:52 -0700", "2025-03-29T09:34:52-07"},
        {"Sun, 13 Jan 2023 11:33:31 +0000", "2023-01-13T11:33:31Z"  },
        // Intentionally wrong date or format
        {"Sat, 30 Feb 2022 15:12:45 -0500", ""                      },
        {"2025-05-20T20:47:45+01",          ""                      },
    };

    for (const auto &testDate : testDatesSet) {
        const std::string isoDate = changelogDateToIso8601(testDate.first);
        g_assert_cmpstr(isoDate.c_str(), ==, testDate.second.c_str());
    }
}

/**
 * A throwaway APT root directory, seeded from a fixture directory in testdata,
 * so an AptJob can open a package cache without root privileges or network.
 * The fixture contains a dpkg "status" file and a flat "Packages" index.
 */
class AptTestRoot
{
public:
    explicit AptTestRoot(const std::string &fixtureName)
    {
        g_autoptr(GError) error = nullptr;
        g_autofree gchar *tmp = g_dir_make_tmp("pk-apt-test-XXXXXX", &error);
        g_assert_no_error(error);
        root = tmp;

        const fs::path fixture = fs::path(testdata_dir) / fixtureName;
        for (const char *dir :
             {"var/lib/dpkg",
              "var/lib/apt/lists/partial",
              "var/cache/apt/archives/partial",
              "etc/apt/preferences.d",
              "etc/apt/sources.list.d",
              "repo"})
            fs::create_directories(root / dir);

        fs::copy_file(fixture / "status", root / "var/lib/dpkg/status");
        std::ofstream(root / "var/lib/dpkg/available").close();
        fs::copy_file(fixture / "Packages", root / "repo/Packages");

        // what "apt update" would have fetched for this source
        const std::string repoUri = "file:" + (root / "repo").string();
        std::ofstream(root / "etc/apt/sources.list") << "deb [trusted=yes] " << repoUri << " ./\n";
        fs::copy_file(fixture / "Packages", root / "var/lib/apt/lists" / URItoFileName(repoUri + "/./Packages"));

        static bool configInitialized = false;
        if (!configInitialized) {
            g_assert_true(pkgInitConfig(*_config));
            configInitialized = true;
        }
        _config->Set("Dir", root.string() + "/");
        _config->Set("Dir::State::status", (root / "var/lib/dpkg/status").string());
        _config->Set("Debug::NoLocking", true);
        _config->Set("APT::Architecture", "amd64");
        _config->Clear("APT::Architectures");
        _config->Set("APT::Architectures::", "amd64");
        g_assert_true(pkgInitSystem(*_config, _system));
    }

    ~AptTestRoot()
    {
        fs::remove_all(root);
    }

    fs::path root;
};

static std::string test_package_id(AptJob &job, const PkgInfo &pi)
{
    g_autofree gchar *pkid = job.aptCacheFile()->buildPackageId(pi.ver);
    return pkid;
}

static const PkgInfo *test_find_pkg(const PkgList &list, const char *name)
{
    for (const auto &pi : list) {
        if (g_strcmp0(pi.ver.ParentPkg().Name(), name) == 0)
            return &pi;
    }
    return nullptr;
}

static void apt_test_updates_new_dependency(void)
{
    AptTestRoot testRoot("cache-auto-deps");

    AptJob job(nullptr);
    g_assert_true(job.init());

    // foo 1.0 -> 2.0 pulls in foo-firmware as a new dependency
    auto plan = job.computeUpdatePlan();
    g_assert_true(plan.has_value());

    g_assert_cmpuint(plan->updates.size(), ==, 1);
    g_assert_cmpuint(plan->installs.size(), ==, 1);
    g_assert_cmpuint(
        plan->removals.size() + plan->obsoleted.size() + plan->downgrades.size() + plan->blocked.size(),
        ==,
        0);
    g_assert_nonnull(test_find_pkg(plan->updates, "foo"));
    g_assert_nonnull(test_find_pkg(plan->installs, "foo-firmware"));
    g_assert_cmpstr(plan->updates[0].ver.VerStr(), ==, "2.0");
    // the new dependency is pulled in automatically, not requested by the user
    g_assert_true(plan->installs[0].mode == InstallMode::Auto);
    g_assert_true(plan->updates[0].mode == InstallMode::Keep);

    // computing the plan must leave no marks behind in the cache
    for (pkgCache::PkgIterator pkg = (*job.aptCacheFile())->PkgBegin(); !pkg.end(); ++pkg)
        g_assert_true((*job.aptCacheFile())[pkg].Keep());

    // the package-IDs we emit for GetUpdates must resolve back to the same plan
    const std::string fooId = test_package_id(job, plan->updates[0]);
    const std::string firmwareId = test_package_id(job, plan->installs[0]);
    g_auto(GStrv) ids = g_new0(gchar *, 3);
    ids[0] = g_strdup(fooId.c_str());
    ids[1] = g_strdup(firmwareId.c_str());

    PkgList rUpdates, rDowngrades, rInstalls, rRemovals, rObsoleted;
    g_assert_true(job.resolvePackageUpdateIds(ids, rUpdates, rDowngrades, rInstalls, rRemovals, rObsoleted));
    g_assert_cmpuint(rUpdates.size(), ==, 1);
    g_assert_cmpuint(rInstalls.size(), ==, 1);
    const std::string rFooId = test_package_id(job, rUpdates[0]);
    const std::string rFirmwareId = test_package_id(job, rInstalls[0]);
    g_assert_cmpstr(rFooId.c_str(), ==, fooId.c_str());
    g_assert_cmpstr(rFirmwareId.c_str(), ==, firmwareId.c_str());
    g_assert_true(rInstalls[0].mode == InstallMode::Auto);

    // an unknown ID is an error, not silently ignored
    g_auto(GStrv) badIds = g_new0(gchar *, 2);
    badIds[0] = g_strdup("nonexistent;1.0;amd64;");
    PkgList unused;
    g_assert_false(job.resolvePackageUpdateIds(badIds, unused, unused, unused, unused, unused));
}

static bool test_pkg_marked_auto(AptJob &job, const char *name)
{
    AptCacheFile *cache = job.aptCacheFile();
    const pkgCache::PkgIterator pkg = (*cache)->FindPkg(name);
    g_assert_false(pkg.end());
    g_assert_true((*cache)[pkg].NewInstall());
    return (*cache)[pkg].Flags & pkgCache::Flag::Auto;
}

/* issue #1025: a dependency pulled in by UpdatePackages must end up automatically installed */
static void apt_test_update_marks_new_dependency_auto(void)
{
    AptTestRoot testRoot("cache-auto-deps");
    AptJob job(nullptr);
    g_assert_true(job.init());

    // what the daemon does for UpdatePackages with the IDs from GetUpdates
    auto plan = job.computeUpdatePlan();
    g_assert_true(plan.has_value());
    g_auto(GStrv) ids = g_new0(gchar *, 3);
    ids[0] = job.aptCacheFile()->buildPackageId(plan->updates[0].ver);
    ids[1] = job.aptCacheFile()->buildPackageId(plan->installs[0].ver);

    TransactionRequest request;
    PkgList downgradeIgnored;
    g_assert_true(job.resolvePackageUpdateIds(
        ids,
        request.update,
        downgradeIgnored,
        request.install,
        request.remove,
        request.remove));
    request.flags = pk_bitfield_from_enums(PK_TRANSACTION_FLAG_ENUM_SIMULATE, -1);
    g_assert_true(job.runTransaction(request));

    g_assert_true(test_pkg_marked_auto(job, "foo-firmware"));
}

/* ...whereas the same package explicitly requested via InstallPackages is manual */
static void apt_test_install_marks_package_manual(void)
{
    AptTestRoot testRoot("cache-auto-deps");
    AptJob job(nullptr);
    g_assert_true(job.init());

    const pkgCache::PkgIterator pkg = (*job.aptCacheFile())->FindPkg("foo-firmware");
    g_assert_false(pkg.end());
    g_auto(GStrv) ids = g_new0(gchar *, 2);
    ids[0] = job.aptCacheFile()->buildPackageId(job.aptCacheFile()->findCandidateVer(pkg));

    TransactionRequest request;
    request.install = job.resolvePackageIds(ids);
    g_assert_cmpuint(request.install.size(), ==, 1);
    request.install[0].mode = InstallMode::Manual;
    request.flags = pk_bitfield_from_enums(PK_TRANSACTION_FLAG_ENUM_SIMULATE, -1);
    g_assert_true(job.runTransaction(request));

    g_assert_false(test_pkg_marked_auto(job, "foo-firmware"));
}

static PkgInfo test_resolve_one(AptJob &job, const char *name, PkBitfield filters = PK_FILTER_ENUM_NONE)
{
    g_auto(GStrv) ids = g_new0(gchar *, 2);
    ids[0] = g_strdup(name);
    const PkgList found = job.resolvePackageIds(ids, filters);
    g_assert_cmpuint(found.size(), ==, 1);
    return found[0];
}

/* a package in dpkg state "rc" (removed, configuration files left) is reported as residual */
static void apt_test_residual_state(void)
{
    AptTestRoot testRoot("cache-auto-deps");
    AptJob job(nullptr);
    g_assert_true(job.init());

    const PkgList all = job.getPackages();
    const PkgInfo *bar = test_find_pkg(all, "bar");
    g_assert_nonnull(bar);
    g_assert_cmpint(job.packageStateFromVer(bar->ver), ==, PK_INFO_ENUM_RESIDUAL);
    g_assert_cmpint(job.packageStateFromVer(test_find_pkg(all, "foo")->ver), ==, PK_INFO_ENUM_INSTALLED);

    // the residual filter selects exactly these packages, the installed filter excludes them
    g_auto(GStrv) names = g_new0(gchar *, 3);
    names[0] = g_strdup("bar");
    names[1] = g_strdup("foo");
    g_assert_cmpuint(job.resolvePackageIds(names, pk_bitfield_value(PK_FILTER_ENUM_RESIDUAL)).size(), ==, 1);
    g_assert_cmpuint(job.resolvePackageIds(names, pk_bitfield_value(PK_FILTER_ENUM_INSTALLED)).size(), ==, 1);
    g_assert_cmpstr(
        job.resolvePackageIds(names, pk_bitfield_value(PK_FILTER_ENUM_RESIDUAL))[0].ver.ParentPkg().Name(),
        ==,
        "bar");
    // (foo resolves to its installed and its candidate version, bar must not be among them)
    const PkgList notResidual = job.resolvePackageIds(names, pk_bitfield_value(PK_FILTER_ENUM_NOT_RESIDUAL));
    g_assert_cmpuint(notResidual.size(), ==, 2);
    g_assert_null(test_find_pkg(notResidual, "bar"));

    // the package-id we hand out resolves back to the same package
    const std::string barId = test_package_id(job, *bar);
    const PkgInfo resolved = test_resolve_one(job, barId.c_str());
    g_assert_cmpstr(resolved.ver.ParentPkg().Name(), ==, "bar");
}

static bool test_simulate_remove(AptJob &job, const char *name, PkFilterEnum filter, PkBitfield extraFlags)
{
    TransactionRequest request;
    request.remove.append(test_resolve_one(job, name, pk_bitfield_value(filter)).ver);
    request.flags = pk_bitfield_value(PK_TRANSACTION_FLAG_ENUM_SIMULATE) | extraFlags;
    return job.runTransaction(request);
}

/* the purge flag turns a removal into a purge, without it only the package is removed */
static void apt_test_purge_remove_flag(void)
{
    {
        AptTestRoot testRoot("cache-auto-deps");
        AptJob job(nullptr);
        g_assert_true(job.init());
        g_assert_true(test_simulate_remove(job, "foo", PK_FILTER_ENUM_INSTALLED, 0));
        const auto &state = (*job.aptCacheFile())[(*job.aptCacheFile())->FindPkg("foo")];
        g_assert_true(state.Delete());
        g_assert_false(state.Purge());
    }
    {
        AptTestRoot testRoot("cache-auto-deps");
        AptJob job(nullptr);
        g_assert_true(job.init());
        g_assert_true(test_simulate_remove(
            job,
            "foo",
            PK_FILTER_ENUM_INSTALLED,
            pk_bitfield_value(PK_TRANSACTION_FLAG_ENUM_PURGE)));
        const auto &state = (*job.aptCacheFile())[(*job.aptCacheFile())->FindPkg("foo")];
        g_assert_true(state.Delete());
        g_assert_true(state.Purge());
    }
}

/* a residual package can only be acted on with the purge flag */
static void apt_test_purge_residual_package(void)
{
    {
        AptTestRoot testRoot("cache-auto-deps");
        AptJob job(nullptr);
        g_assert_true(job.init());
        g_assert_true(test_simulate_remove(job, "bar", PK_FILTER_ENUM_RESIDUAL, 0));
        g_assert_true((*job.aptCacheFile())[(*job.aptCacheFile())->FindPkg("bar")].Keep());
    }
    {
        AptTestRoot testRoot("cache-auto-deps");
        AptJob job(nullptr);
        g_assert_true(job.init());
        g_assert_true(test_simulate_remove(
            job,
            "bar",
            PK_FILTER_ENUM_RESIDUAL,
            pk_bitfield_value(PK_TRANSACTION_FLAG_ENUM_PURGE)));
        g_assert_true((*job.aptCacheFile())[(*job.aptCacheFile())->FindPkg("bar")].Purge());
        // nothing else was touched
        g_assert_true((*job.aptCacheFile())[(*job.aptCacheFile())->FindPkg("foo")].Keep());
    }
}

static const char *test_repo_key =
    "-----BEGIN PGP PUBLIC KEY BLOCK-----\n"
    "\n"
    "mDMEayh4/hYJKwYBBAHaRw8BAQdAorL4wJbbgzSnU7XG4gWlpKmr2wW1itS+ba9T\n"
    "9pEKH9G0JlBhY2thZ2VLaXQgVGVzdCBLZXkgPHRlc3RAZXhhbXBsZS5vcmc+iJAE\n"
    "=eIOd\n"
    "-----END PGP PUBLIC KEY BLOCK-----\n";

static AptRepoSpec test_repo_spec()
{
    AptRepoSpec spec;
    spec.id = "org.example.product";
    spec.name = "Example Product";
    spec.url = "https://packages.example.org/apt";
    spec.suites = {"stable", "testing"};
    spec.components = {"main", "extra"};
    spec.keys = {test_repo_key};
    return spec;
}

static std::string read_file(const fs::path &path)
{
    std::ifstream file(path);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

static void assert_file_content(const fs::path &path, const std::string &expected)
{
    // g_assert_cmpstr keeps the pointers past the statement that made them
    const std::string content = read_file(path);
    g_assert_cmpstr(content.c_str(), ==, expected.c_str());
}

static void apt_test_repo_install_render(void)
{
    // the architectures of the stanza depend on those of the system
    AptTestRoot testRoot("cache-auto-deps");
    auto spec = test_repo_spec();

    // the empty line of the key is a dot, and no line of the stanza is empty
    auto stanza = apt_repo_render_stanza(spec);
    g_assert_true(stanza.has_value());
    g_assert_cmpstr(
        stanza->c_str(),
        ==,
        "X-Repolib-Name: Example Product\n"
        "Types: deb\n"
        "URIs: https://packages.example.org/apt\n"
        "Suites: stable testing\n"
        "Components: main extra\n"
        "Signed-By:\n"
        " -----BEGIN PGP PUBLIC KEY BLOCK-----\n"
        " .\n"
        " mDMEayh4/hYJKwYBBAHaRw8BAQdAorL4wJbbgzSnU7XG4gWlpKmr2wW1itS+ba9T\n"
        " 9pEKH9G0JlBhY2thZ2VLaXQgVGVzdCBLZXkgPHRlc3RAZXhhbXBsZS5vcmc+iJAE\n"
        " =eIOd\n"
        " -----END PGP PUBLIC KEY BLOCK-----\n");

    // without a name, with a second key, and with architectures, of which the
    // system has only one
    spec.name.clear();
    spec.architectures = {"arm64", "amd64", "riscv64"};
    spec.keys.push_back(test_repo_key);
    stanza = apt_repo_render_stanza(spec);
    g_assert_true(stanza.has_value());
    g_assert_true(stanza->starts_with("Types: deb\n"));
    g_assert_nonnull(strstr(stanza->c_str(), "\nArchitectures: amd64\nSigned-By:\n"));
    g_assert_nonnull(
        strstr(stanza->c_str(), " -----END PGP PUBLIC KEY BLOCK-----\n -----BEGIN PGP PUBLIC KEY BLOCK-----\n .\n"));
    g_assert_null(strstr(stanza->c_str(), "\n\n"));

    // a repository for other architectures only is of no use here
    spec = test_repo_spec();
    spec.architectures = {"arm64", "riscv64"};
    auto foreign = apt_repo_render_stanza(spec);
    g_assert_false(foreign.has_value());
    g_assert_cmpint(foreign.error().code, ==, PK_ERROR_ENUM_REPO_NOT_SUPPORTED_ON_OS);

    // a repository without a suite, a component or a key gives no stanza
    spec = test_repo_spec();
    spec.suites.clear();
    g_assert_false(apt_repo_render_stanza(spec).has_value());
    spec = test_repo_spec();
    spec.components.clear();
    g_assert_false(apt_repo_render_stanza(spec).has_value());
    spec = test_repo_spec();
    spec.keys.clear();
    g_assert_false(apt_repo_render_stanza(spec).has_value());

    // a key must be one armored block, or the stanza could gain fields
    for (const std::string &key : {
             std::string("mDMEayh4\n"),
             std::string("-----BEGIN PGP PUBLIC KEY BLOCK-----\n\nmDME\n"),
             std::string(test_repo_key) + test_repo_key,
             std::string(test_repo_key) + "Trusted: yes\n",
             std::string("Trusted: yes\n") + test_repo_key,
         }) {
        spec = test_repo_spec();
        spec.keys = {key};
        const auto bad = apt_repo_render_stanza(spec);
        g_assert_false(bad.has_value());
        g_assert_cmpint(bad.error().code, ==, PK_ERROR_ENUM_REPO_FILE_INVALID);
    }
}

static void apt_test_repo_install_write(void)
{
    AptTestRoot testRoot("cache-auto-deps");
    const fs::path partsDir = testRoot.root / "etc/apt/sources.list.d";
    const std::string path = apt_repo_file_path("org.example.product");
    g_assert_true(fs::path(path) == partsDir / "org.example.product.sources");

    // a new file is complete, readable for everyone, and leaves nothing behind
    g_assert_true(apt_repo_write_file(path, "first\n", false).has_value());
    assert_file_content(path, "first\n");
    g_assert_true((fs::status(path).permissions() & fs::perms::mask) == fs::perms(0644));
    g_assert_cmpint(std::distance(fs::directory_iterator(partsDir), fs::directory_iterator{}), ==, 1);

    // an existing file is not replaced unless asked for
    auto written = apt_repo_write_file(path, "second\n", false);
    g_assert_false(written.has_value());
    g_assert_true(written.error() == std::errc::file_exists);
    assert_file_content(path, "first\n");
    g_assert_cmpint(std::distance(fs::directory_iterator(partsDir), fs::directory_iterator{}), ==, 1);

    g_assert_true(apt_repo_write_file(path, "third\n", true).has_value());
    assert_file_content(path, "third\n");

    // a link that leads nowhere is in the way as well
    const fs::path dangling = partsDir / "org.example.dangling.sources";
    fs::create_symlink(partsDir / "missing", dangling);
    written = apt_repo_write_file(dangling.string(), "fourth\n", false);
    g_assert_false(written.has_value());
    g_assert_true(written.error() == std::errc::file_exists);
    g_assert_false(fs::exists(partsDir / "missing"));
}

static void apt_test_repo_install_readback(void)
{
    AptTestRoot testRoot("cache-auto-deps");
    const auto spec = test_repo_spec();
    const std::string path = apt_repo_file_path(spec.id);
    const auto stanza = apt_repo_render_stanza(spec);
    g_assert_true(stanza.has_value());
    g_assert_true(apt_repo_write_file(path, *stanza, false).has_value());

    // APT itself reads the file, as one source per suite
    pkgSourceList aptSources;
    g_assert_true(aptSources.Read(path));
    g_assert_false(aptSources.empty());
    g_assert_cmpint(std::distance(aptSources.begin(), aptSources.end()), ==, 2);
    g_assert_false(_error->PendingError());

    // and so does our own reader, which knows the repository by the name of its file
    SourcesList sources;
    g_assert_true(sources.ReadSources());
    guint found = 0;
    for (const auto &rec : sources.SourceRecords) {
        if (rec->SourceFile != path)
            continue;
        found++;
        g_assert_cmpstr(rec->Name.c_str(), ==, "Example Product");
        const std::string sections = rec->joinedSections();
        g_assert_cmpstr(sections.c_str(), ==, "main extra");
        g_assert_false(rec->Type & SourcesList::Disabled);
        const auto plainId = sources.PlainRepoId(*rec);
        g_assert_true(plainId.has_value());
        g_assert_cmpstr(plainId->c_str(), ==, "org.example.product");
    }
    g_assert_cmpuint(found, ==, 2);

    // the key is still one field of the stanza
    Deb822File file;
    g_assert_true(file.load(path));
    g_assert_cmpuint(file.stanzaCount(), ==, 1);
    const auto signedBy = file.getFieldValue(0, "Signed-By");
    g_assert_true(signedBy.has_value());
    g_assert_nonnull(strstr(signedBy->c_str(), "-----BEGIN PGP PUBLIC KEY BLOCK-----\n .\n mDME"));
    g_assert_nonnull(strstr(signedBy->c_str(), "-----END PGP PUBLIC KEY BLOCK-----"));
}

static void apt_test_repo_install_plain_id(void)
{
    AptTestRoot testRoot("cache-auto-deps");
    const fs::path partsDir = testRoot.root / "etc/apt/sources.list.d";
    const std::string oneStanza = "Types: deb\nURIs: https://one.example.org/apt\nSuites: stable\nComponents: main\n";

    std::ofstream(partsDir / "org.example.one.sources") << oneStanza;
    std::ofstream(partsDir / "org.example.two.sources")
        << oneStanza << "\nTypes: deb\nURIs: https://two.example.org/apt\nSuites: stable\nComponents: main\n";
    std::ofstream(partsDir / "single.sources")
        << "Types: deb\nURIs: https://single.example.org/apt\nSuites: stable\nComponents: main\n";
    std::ofstream(partsDir / "org.example.list.list") << "deb https://list.example.org/apt stable main\n";

    SourcesList sources;
    g_assert_true(sources.ReadSources());
    guint plain = 0;
    for (const auto &rec : sources.SourceRecords) {
        if (rec->Type & SourcesList::Comment)
            continue;
        const auto plainId = sources.PlainRepoId(*rec);
        if (fs::path(rec->SourceFile).filename() == "org.example.one.sources") {
            g_assert_true(plainId.has_value());
            g_assert_cmpstr(plainId->c_str(), ==, "org.example.one");
            plain++;
        } else {
            // several repositories in one file, a name that is no reverse-DNS ID,
            // the old format, and the main sources file
            g_assert_false(plainId.has_value());
            g_assert_nonnull(strchr(rec->repoId().c_str(), ':'));
        }
    }
    g_assert_cmpuint(plain, ==, 1);
}

static void apt_test_repo_install_conflicts(void)
{
    AptTestRoot testRoot("cache-auto-deps");
    const fs::path partsDir = testRoot.root / "etc/apt/sources.list.d";
    const auto spec = test_repo_spec();

    auto checked = apt_repo_check_conflicts(spec);
    g_assert_true(checked.has_value());
    g_assert_true(_error->empty());

    // the same location in any spelling and state is the same repository
    const std::vector<std::pair<std::string, std::string>> existing = {
        {"other.sources", "Types: deb\nURIs: https://packages.example.org/apt/\nSuites: oldstable\nComponents: main\n"},
        {"other.sources", "Types: deb\nURIs: http://packages.example.org/apt\nSuites: stable\nComponents: main\n"     },
        {"other.sources",
         "Types: deb-src\nURIs: https://Packages.Example.org/apt\nSuites: stable\nComponents: main\nEnabled: no\n"    },
        {"other.list",    "deb https://packages.example.org/apt stable main\n"                                        },
        {"other.list",    "# deb https://packages.example.org/apt stable main\n"                                      },
    };
    for (const auto &[name, content] : existing) {
        std::ofstream(partsDir / name) << content;
        checked = apt_repo_check_conflicts(spec);
        g_assert_false(checked.has_value());
        g_assert_cmpint(checked.error().code, ==, PK_ERROR_ENUM_REPO_ALREADY_EXISTS);
        fs::remove(partsDir / name);
    }

    // while another path on the same host is another repository
    std::ofstream(partsDir / "other.sources")
        << "Types: deb\nURIs: https://packages.example.org/apt2\nSuites: stable\nComponents: main\n";
    g_assert_true(apt_repo_check_conflicts(spec).has_value());
    fs::remove(partsDir / "other.sources");

    // the file of the repository exists
    std::ofstream(partsDir / "org.example.product.sources") << "";
    checked = apt_repo_check_conflicts(spec);
    g_assert_false(checked.has_value());
    g_assert_cmpint(checked.error().code, ==, PK_ERROR_ENUM_REPO_ALREADY_EXISTS);
    fs::remove(partsDir / "org.example.product.sources");

    // a disabled stanza may lack what APT would not look at anyway
    std::ofstream(partsDir / "incomplete.sources") << "Types: deb\nURIs: https://x.example.org\nEnabled: no\n";
    g_assert_true(apt_repo_check_conflicts(spec).has_value());
    fs::remove(partsDir / "incomplete.sources");

    // sources that can not be read may hide anything
    std::ofstream(partsDir / "broken.sources") << "URIs: https://broken.example.org\n";
    checked = apt_repo_check_conflicts(spec);
    g_assert_false(checked.has_value());
    g_assert_cmpint(checked.error().code, ==, PK_ERROR_ENUM_FAILED_CONFIG_PARSING);
    g_assert_true(_error->empty());
}

static void apt_test_repo_install_enable(void)
{
    AptTestRoot testRoot("cache-auto-deps");
    const auto spec = test_repo_spec();
    const std::string path = apt_repo_file_path(spec.id);
    const auto stanza = apt_repo_render_stanza(spec);
    g_assert_true(stanza.has_value());
    g_assert_true(apt_repo_write_file(path, *stanza, false).has_value());

    // disabling adds one field and changes nothing else, so the key stays intact
    g_assert_true(apt_repo_file_set_enabled(path, false).has_value());
    assert_file_content(path, *stanza + "Enabled: no\n");
    SourcesList disabled;
    g_assert_true(disabled.ReadSources());
    for (const auto &rec : disabled.SourceRecords) {
        if (rec->SourceFile == path)
            g_assert_true(rec->Type & SourcesList::Disabled);
    }

    // twice is the same as once
    g_assert_true(apt_repo_file_set_enabled(path, false).has_value());
    assert_file_content(path, *stanza + "Enabled: no\n");

    // enabling gives the file as it was written
    g_assert_true(apt_repo_file_set_enabled(path, true).has_value());
    assert_file_content(path, *stanza);

    // the name of the field may be spelled in any case, and the mode of the file stays
    assert_file_content(path, *stanza);
    std::ofstream(path, std::ios::app) << "enabled: no\n";
    fs::permissions(path, fs::perms(0600));
    g_assert_true(apt_repo_file_set_enabled(path, true).has_value());
    assert_file_content(path, *stanza);
    g_assert_true(apt_repo_file_set_enabled(path, false).has_value());
    g_assert_true(apt_repo_file_set_enabled(path, false).has_value());
    assert_file_content(path, *stanza + "Enabled: no\n");
    g_assert_true((fs::status(path).permissions() & fs::perms::mask) == fs::perms(0600));
    g_assert_true(apt_repo_file_set_enabled(path, true).has_value());

    // a link to the file stays a link
    const fs::path partsDir = fs::path(path).parent_path();
    const fs::path realFile = testRoot.root / "etc/apt/org.example.linked.sources";
    fs::rename(path, realFile);
    fs::create_symlink(realFile, path);
    g_assert_true(apt_repo_file_set_enabled(path, false).has_value());
    g_assert_true(fs::is_symlink(path));
    assert_file_content(realFile, *stanza + "Enabled: no\n");
    g_assert_cmpint(std::distance(fs::directory_iterator(partsDir), fs::directory_iterator{}), ==, 1);
    g_assert_true(apt_repo_file_set_enabled(path, true).has_value());
    fs::remove(path);
    fs::rename(realFile, path);

    // a file with more than one repository is not touched
    std::ofstream(path, std::ios::app) << "\nTypes: deb\nURIs: https://b.example.org\nSuites: x\nComponents: y\n";
    const std::string two = read_file(path);
    g_assert_false(apt_repo_file_set_enabled(path, false).has_value());
    assert_file_content(path, two);
}

static void apt_test_sources_long_line(void)
{
    AptTestRoot testRoot("cache-auto-deps");
    const fs::path partsDir = testRoot.root / "etc/apt/sources.list.d";

    // lines of any length are read, as APT does
    const std::string keyring = "/usr/share/keyrings/" + std::string(600, 'k') + ".gpg";
    std::ofstream(partsDir / "long.list")
        << "# " << std::string(700, 'c') << "\n"
        << "deb [signed-by=" << keyring << "] https://long.example.org/apt stable main\n"
        << "deb https://short.example.org/apt stable main\n";

    SourcesList sources;
    g_assert_true(sources.ReadSources());
    guint found = 0;
    for (const auto &rec : sources.SourceRecords) {
        if (rec->Type & SourcesList::Comment)
            continue;
        if (rec->PrimaryURI == "https://long.example.org/apt/" || rec->PrimaryURI == "https://short.example.org/apt/")
            found++;
    }
    g_assert_cmpuint(found, ==, 2);
}

static void apt_test_sources_update_only_file(void)
{
    AptTestRoot testRoot("cache-auto-deps");
    const fs::path partsDir = testRoot.root / "etc/apt/sources.list.d";
    const std::string untouched =
        "Types: deb\nURIs: https://untouched.example.org/apt\nSuites: stable testing\nComponents: main\n";
    std::ofstream(partsDir / "untouched.sources") << untouched;
    std::ofstream(partsDir / "changed.sources")
        << "Types: deb\nURIs: https://changed.example.org/apt\nSuites: stable\nComponents: main\n";

    SourcesList sources;
    g_assert_true(sources.ReadSources());
    std::string changedFile;
    for (const auto &rec : sources.SourceRecords) {
        if (fs::path(rec->SourceFile).filename() != "changed.sources")
            continue;
        rec->Type |= SourcesList::Disabled;
        changedFile = rec->SourceFile;
    }
    g_assert_false(changedFile.empty());

    // only the file of the changed record is written
    g_assert_true(sources.UpdateSources(changedFile));
    g_assert_nonnull(strstr(read_file(changedFile).c_str(), "Enabled: no"));
    assert_file_content(partsDir / "untouched.sources", untouched);
}

static void apt_test_repo_install_refused(void)
{
    AptTestRoot testRoot("cache-auto-deps");
    const fs::path partsDir = testRoot.root / "etc/apt/sources.list.d";
    AptJob job(nullptr);

    // a refused repository leaves no file behind, and nothing on the error stack
    auto spec = test_repo_spec();
    spec.architectures = {"riscv64"};
    auto installed = job.installRepository(spec);
    g_assert_false(installed.has_value());
    g_assert_cmpint(installed.error().code, ==, PK_ERROR_ENUM_REPO_NOT_SUPPORTED_ON_OS);

    spec = test_repo_spec();
    spec.keys = {"not a key\n"};
    installed = job.installRepository(spec);
    g_assert_false(installed.has_value());
    g_assert_cmpint(installed.error().code, ==, PK_ERROR_ENUM_REPO_FILE_INVALID);

    spec = test_repo_spec();
    std::ofstream(partsDir / "other.sources")
        << "Types: deb\nURIs: https://packages.example.org/apt\nSuites: stable\nComponents: main\n";
    installed = job.installRepository(spec);
    g_assert_false(installed.has_value());
    g_assert_cmpint(installed.error().code, ==, PK_ERROR_ENUM_REPO_ALREADY_EXISTS);

    g_assert_false(fs::exists(partsDir / "org.example.product.sources"));
    g_assert_cmpint(std::distance(fs::directory_iterator(partsDir), fs::directory_iterator{}), ==, 1);
    g_assert_true(_error->empty());
}

static void apt_test_deb_file_open_error(void)
{
    const std::string missing = testdata_dir + "/does-not-exist.deb";
    const auto deb = DebFile::open(missing);
    g_assert_false(deb.has_value());
    g_assert_true(deb.error().find(missing) != std::string::npos);
}

int main(int argc, char **argv)
{
    if (argc == 0)
        g_error("No test directory specified!");

    g_assert_nonnull(argv[1]);
    testdata_dir = std::string(argv[1]);
    if (!testdata_dir.empty() && testdata_dir.back() == '/')
        testdata_dir.pop_back();
    g_assert_true(g_file_test(testdata_dir.c_str(), G_FILE_TEST_EXISTS));

    g_setenv("G_MESSAGES_DEBUG", "all", TRUE);
    g_test_init(&argc, &argv, NULL);

    /* tests go here */
    g_test_add_func("/apt/gst-matcher/bad-codec", apt_test_gst_matcher_bad_codec);
    g_test_add_func("/apt/gst-matcher/with-caps", apt_test_gst_matcher_with_caps);
    g_test_add_func("/apt/gst-matcher/without-caps", apt_test_gst_matcher_without_caps);
    g_test_add_func("/apt/gst-matcher/bad-caps", apt_test_gst_matcher_bad_caps);
    g_test_add_func("/apt/deb822/readwrite", apt_test_deb822);
    g_test_add_func("/apt/deb-file/open-error", apt_test_deb_file_open_error);
    g_test_add_func("/apt/sources/read", apt_test_sources_read);
    g_test_add_func("/apt/sources/write", apt_test_sources_write);
    g_test_add_func("/apt/sources/source-record-assign", apt_test_source_record_assign);
    g_test_add_func("/apt/sources/long-line", apt_test_sources_long_line);
    g_test_add_func("/apt/sources/update-only-file", apt_test_sources_update_only_file);
    g_test_add_func("/apt/repo-install/render", apt_test_repo_install_render);
    g_test_add_func("/apt/repo-install/write", apt_test_repo_install_write);
    g_test_add_func("/apt/repo-install/readback", apt_test_repo_install_readback);
    g_test_add_func("/apt/repo-install/plain-id", apt_test_repo_install_plain_id);
    g_test_add_func("/apt/repo-install/conflicts", apt_test_repo_install_conflicts);
    g_test_add_func("/apt/repo-install/enable", apt_test_repo_install_enable);
    g_test_add_func("/apt/repo-install/refused", apt_test_repo_install_refused);
    g_test_add_func("/apt/utils/changelog-date", apt_test_changelog_date);
    g_test_add_func("/apt/updates/new-dependency", apt_test_updates_new_dependency);
    g_test_add_func("/apt/updates/new-dependency-auto", apt_test_update_marks_new_dependency_auto);
    g_test_add_func("/apt/install/package-manual", apt_test_install_marks_package_manual);
    g_test_add_func("/apt/residual/state", apt_test_residual_state);
    g_test_add_func("/apt/purge/remove-flag", apt_test_purge_remove_flag);
    g_test_add_func("/apt/purge/residual-package", apt_test_purge_residual_package);

    return g_test_run();
}
