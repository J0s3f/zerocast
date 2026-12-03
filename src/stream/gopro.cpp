/*
 * SPDX-License-Identifier: MIT
 */

#include "gopro.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace stream {

namespace {

constexpr const char* kPrefix = "gopro:";
constexpr const char* kGoProVendor = "2672";  // GoPro, Inc.

std::string read_line(const std::string& path)
{
    std::string out;
    if (FILE* f = std::fopen(path.c_str(), "r")) {
        char buf[128] = {0};
        if (std::fgets(buf, sizeof(buf), f))
            out = buf;
        std::fclose(f);
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' '))
        out.pop_back();
    return out;
}

std::vector<std::string> dir_entries(const std::string& path)
{
    std::vector<std::string> names;
    if (DIR* d = ::opendir(path.c_str())) {
        while (dirent* e = ::readdir(d)) {
            if (e->d_name[0] != '.')
                names.push_back(e->d_name);
        }
        ::closedir(d);
    }
    std::sort(names.begin(), names.end());
    return names;
}

// IPv4 address of a network interface, "" if it has none.
std::string interface_ip(const std::string& ifname)
{
    std::string result;
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0)
        return result;
    for (ifaddrs* a = list; a; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || ifname != a->ifa_name)
            continue;
        char buf[INET_ADDRSTRLEN] = {0};
        const auto* in = reinterpret_cast<const sockaddr_in*>(a->ifa_addr);
        if (::inet_ntop(AF_INET, &in->sin_addr, buf, sizeof(buf)))
            result = buf;
        break;
    }
    ::freeifaddrs(list);
    return result;
}

}  // namespace

bool is_gopro_device(const std::string& device)
{
    // The address ends up in shell commands (and can come from the config file or the web page), so it
    // must be a plain dotted IPv4 address and nothing else.
    if (device.rfind(kPrefix, 0) != 0)
        return false;
    const std::string ip = device.substr(std::strlen(kPrefix));
    int dots = 0, digits = 0, value = 0;
    for (char ch : ip) {
        if (ch == '.') {
            if (digits == 0)
                return false;
            ++dots;
            digits = 0;
            value = 0;
        } else if (ch >= '0' && ch <= '9') {
            value = value * 10 + (ch - '0');
            if (++digits > 3 || value > 255)
                return false;
        } else {
            return false;
        }
    }
    return dots == 3 && digits > 0;
}

std::string gopro_ip(const std::string& device)
{
    return is_gopro_device(device) ? device.substr(std::strlen(kPrefix)) : std::string();
}

std::string gopro_camera_ip_for_host(const std::string& host_ip)
{
    int a = 0, b = 0, c = 0, d = 0;
    char tail = 0;
    if (std::sscanf(host_ip.c_str(), "%d.%d.%d.%d%c", &a, &b, &c, &d, &tail) != 4)
        return "";
    // 172.2X.1XX.n: the GoPro derives the subnet from the last three digits of its serial number.
    if (a != 172 || b < 20 || b > 29 || c < 100 || c > 199 || d < 0 || d > 255)
        return "";
    return "172." + std::to_string(b) + "." + std::to_string(c) + ".51";
}

std::vector<UsbCamera> list_gopro_cameras()
{
    std::vector<UsbCamera> found;
    const std::string usb = "/sys/bus/usb/devices";
    for (const std::string& dev : dir_entries(usb)) {
        const std::string base = usb + "/" + dev;
        if (read_line(base + "/idVendor") != kGoProVendor)
            continue;
        // The camera's network function is an interface of this USB device: <dev>:1.N/net/<ifname>.
        std::string ip;
        for (const std::string& intf : dir_entries(base)) {
            if (intf.rfind(dev + ":", 0) != 0)
                continue;
            for (const std::string& ifname : dir_entries(base + "/" + intf + "/net")) {
                ip = gopro_camera_ip_for_host(interface_ip(ifname));
                if (!ip.empty())
                    break;
            }
            if (!ip.empty())
                break;
        }
        if (ip.empty())
            continue;  // not in webcam-capable network mode yet, or the link has no address
        std::string name = read_line(base + "/product");
        if (name.empty())
            name = "GoPro";
        else if (name.rfind("GoPro", 0) != 0)
            name = "GoPro " + name;
        found.push_back({std::string(kPrefix) + ip, name});
    }
    return found;
}

std::vector<CaptureMode> gopro_modes()
{
    return {{"h264", 1920, 1080, 30.0}, {"h264", 1280, 720, 30.0}, {"h264", 854, 480, 30.0}};
}

int gopro_res_code(int height)
{
    if (height >= 1000)
        return 12;
    if (height >= 600)
        return 7;
    return 4;
}

bool gopro_passthrough(const VideoSettings& video, const Sources& sources)
{
    const bool size_ok = (video.width == 1280 && video.height == 720) || (video.width == 854 && video.height == 480);
    return size_ok && video.bitrate_kbps >= 6000 && normalize_rotation(sources.usb_rotation) == 0;
}

std::string gopro_start_script(const std::string& ip, int res, int port)
{
    const std::string base = "http://" + ip + ":8080";
    const std::string r = std::to_string(res);
    const std::string p = std::to_string(port);
    // Open GoPro: enable wired control, leave any earlier webcam session, start the stream. Linear
    // field of view (fov=4) first; models that reject it get the camera's own default. The camera's
    // webcam state machine can be slow or stuck, so each call is retried and everything is quiet:
    // stdout carries the video.
    std::string s;
    s += "g() { curl -s -f -m 5 -o /dev/null \"$1\" >/dev/null 2>&1; }; ";
    s += "g '" + base + "/gopro/camera/control/wired_usb?p=1'; ";
    s += "g '" + base + "/gopro/webcam/stop'; ";
    s += "for t in 1 2 3; do ";
    s += "g '" + base + "/gopro/webcam/start?res=" + r + "&fov=4&port=" + p + "' && break; ";
    s += "g '" + base + "/gopro/webcam/start?res=" + r + "&port=" + p + "' && break; ";
    s += "sleep 1; done";
    return s;
}

std::string gopro_stop_script(const std::string& ip)
{
    const std::string base = "http://" + ip + ":8080";
    return "curl -s -m 4 -o /dev/null '" + base + "/gopro/webcam/stop' >/dev/null 2>&1; curl -s -m 4 -o /dev/null '" +
           base + "/gopro/webcam/exit' >/dev/null 2>&1";
}

}  // namespace stream
