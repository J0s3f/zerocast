/*
 * SPDX-License-Identifier: MIT
 */

// GoPro cameras (HERO9 and newer) as a USB webcam source.
//
// A wired GoPro is not a UVC device: it shows up as a USB network adapter (CDC-NCM). The camera
// takes 172.2X.1XX.51 on that link and, once told to (Open GoPro "webcam" API, plain HTTP on port
// 8080), sends its live picture as H.264 in MPEG-TS over UDP to the host. To the rest of ZeroCast
// it is simply one more entry in the USB camera list: the device name is "gopro:<camera ip>", it
// uses the same size / rate / rotate settings as a webcam, and the pipeline reads the UDP stream
// instead of a /dev/videoN node.

#pragma once

#include "pipeline.h"

#include <string>
#include <vector>

namespace stream {

constexpr int kGoProUdpPort = 8554;

// "gopro:172.21.123.51" -> true
bool is_gopro_device(const std::string& device);
// "gopro:172.21.123.51" -> "172.21.123.51" ("" if it is not a GoPro device string)
std::string gopro_ip(const std::string& device);

// The camera's address for a host address on its USB link: the camera is always .51 of the host's
// 172.2X.1XX.0/24 subnet. "" if host_ip is not an address of that shape.
std::string gopro_camera_ip_for_host(const std::string& host_ip);

// GoPros plugged in over USB whose network link is up, found from sysfs (USB vendor 2672) and the
// address of the NCM interface. No network traffic, so it is cheap enough for the UI to call often.
std::vector<UsbCamera> list_gopro_cameras();

// What a GoPro in webcam mode delivers: H.264 at 1080p, 720p or 480p, 25 or 30 fps depending on the camera's region ("h264" format).
std::vector<CaptureMode> gopro_modes();

// The Open GoPro webcam "res" code for a capture height: 12 = 1080p, 7 = 720p, 4 = 480p.
int gopro_res_code(int height);

// Whether the camera's own H.264 stream can go to the destinations as it is, without decoding and
// re-encoding (about 5 % of one core, against 30 % or more for a transcode). What the camera sends
// is fixed: H.264 High at about 8 Mbit/s, 25 fps, a keyframe every 0.52 s, at 1080p, 720p or 480p.
// So it is forwarded only when that is what the settings ask for: the 720p or 480p output size,
// the top bitrate setting (the camera's rate is above every lower choice) and no 180 degree flip.
// Anything else is decoded by the hardware decoder and encoded to the chosen settings.
bool gopro_passthrough(const VideoSettings& video, const Sources& sources);

// Whether the camera's stream is converted by zerocast-recode (hardware decoder, then the hardware image
// processor for scaling and flipping, then the hardware encoder, see tools/recode) rather than by ffmpeg: when it
// is not forwarded as it is, the camera sends 720p or 1080p, the output has the same aspect ratio (a different size
// is scaled), and the helper is installed. ZEROCAST_RECODE=off (or a missing helper) leaves the conversion to ffmpeg.
bool gopro_recode(const VideoSettings& video, const Sources& sources);

// The same for a USB webcam (UVC) that is asked for MJPEG at a known size and the output frame rate.
bool webcam_recode(const VideoSettings& video, const Sources& sources);

// Shell lines (for the pipeline's `sh -c`) that put the camera into webcam mode streaming to this
// host, and that take it out again. Both ignore errors and print nothing, so they cannot disturb
// the video on stdout.
std::string gopro_start_script(const std::string& ip, int res, int port = kGoProUdpPort);
std::string gopro_stop_script(const std::string& ip);

}  // namespace stream
