/*
 * SPDX-License-Identifier: MIT
 */

// zerocast-recode: hardware transcoder for the CardputerZero (Raspberry Pi CM0).
//
// Reads a compressed video stream on stdin (H.264 in MPEG-TS, or Motion JPEG frames one after the other),
// decodes it with the Pi's hardware codec, hands each decoded picture straight to the hardware H.264
// encoder through a shared dma-buf (no copy, nothing touches the CPU in between) and writes the result to
// stdout as MPEG-TS (video only). ffmpeg in front of it demuxes the camera; ffmpeg behind it adds the audio
// and talks to the streaming service.
//
//   zerocast-recode --codec h264|mjpeg --size WxH [--fps N] [--in-fps N] [--bitrate KBPS] [--gop FRAMES] [--verbose]
//                   [--udp PORT] [--decoder /dev/video10] [--encoder /dev/video11]
//
// --udp reads the MPEG-TS from a UDP port (a GoPro sends it there) instead of stdin; other streams in it, such
// as audio, are skipped.
//
// --size must be the size of the input stream. The result has that size too, unless --out-size asks for another
// one: the hardware image processor (ISP) then scales it, between decoder and encoder, without a copy either.
// Exit status 0 on end of input or SIGINT/SIGTERM, 1 on errors (reason on stderr).

#include <linux/videodev2.h>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

volatile sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

bool g_verbose = false;

[[noreturn]] void die(const char* what)
{
    const int e = errno;
    std::fprintf(stderr, "zerocast-recode: %s", what);
    if (e)
        std::fprintf(stderr, ": %s", std::strerror(e));
    std::fprintf(stderr, "\n");
    std::exit(1);
}

void note(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char* fmt, ...)
{
    if (!g_verbose)
        return;
    va_list ap;
    va_start(ap, fmt);
    std::fprintf(stderr, "zerocast-recode: ");
    std::vfprintf(stderr, fmt, ap);
    std::fprintf(stderr, "\n");
    va_end(ap);
}

int xioctl(int fd, unsigned long req, void* arg)
{
    int r;
    do {
        r = ioctl(fd, req, arg);
    } while (r < 0 && errno == EINTR);
    return r;
}

double mono_sec()
{
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) / 1e9;
}

// ---------------------------------------------------------------------------------------------
// MPEG-TS output: one H.264 video stream, PAT/PMT repeated at every keyframe.
// ---------------------------------------------------------------------------------------------

uint32_t crc32_mpeg(const uint8_t* d, size_t n)
{
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < n; ++i) {
        crc ^= static_cast<uint32_t>(d[i]) << 24;
        for (int b = 0; b < 8; ++b)
            crc = (crc & 0x80000000u) ? (crc << 1) ^ 0x04c11db7u : crc << 1;
    }
    return crc;
}

class TsWriter {
public:
    explicit TsWriter(int fd) : fd_(fd)
    {
        out_.reserve(188 * 128);
        // Output must not hold the whole recoder up: a downstream stage that stalls for a moment (ffmpeg waiting
        // for the microphone) would otherwise stop the hardware, and the pictures behind it would pile up in the
        // camera's pipe. The pipe is made roomy and writes do not block; what does not fit waits in q_.
        fcntl(fd_, F_SETPIPE_SZ, 1 << 20);
        fcntl(fd_, F_SETFL, fcntl(fd_, F_GETFL, 0) | O_NONBLOCK);
    }
    bool pending() const { return qoff_ < q_.size(); }
    int fd() const { return fd_; }
    void pump()
    {
        while (qoff_ < q_.size()) {
            const ssize_t n = ::write(fd_, q_.data() + qoff_, q_.size() - qoff_);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    return;
                std::exit(0);  // downstream closed: the stream was stopped
            }
            qoff_ += static_cast<size_t>(n);
        }
        q_.clear();
        qoff_ = 0;
    }
    // Wait until everything has been handed over.
    void drain()
    {
        while (pending()) {
            pump();
            if (pending()) {
                pollfd p{fd_, POLLOUT, 0};
                poll(&p, 1, 100);
            }
        }
    }

    // pts90: presentation time in 90 kHz ticks. Writes one access unit as one PES packet.
    void write_frame(const uint8_t* data, size_t size, int64_t pts90, bool keyframe)
    {
        if (keyframe || (frames_++ % 50) == 0)
            write_psi();

        std::vector<uint8_t> payload;
        payload.reserve(14 + size);
        const uint8_t pes[14] = {0,
                                 0,
                                 1,
                                 0xe0,  // start code, video stream 0
                                 0,
                                 0,  // PES length 0: unbounded
                                 0x80,
                                 0x80,  // PTS only
                                 5,
                                 static_cast<uint8_t>(0x21 | (((pts90 >> 30) & 7) << 1)),
                                 static_cast<uint8_t>((pts90 >> 22) & 0xff),
                                 static_cast<uint8_t>(0x01 | (((pts90 >> 15) & 0x7f) << 1)),
                                 static_cast<uint8_t>((pts90 >> 7) & 0xff),
                                 static_cast<uint8_t>(0x01 | ((pts90 & 0x7f) << 1))};
        payload.insert(payload.end(), pes, pes + sizeof(pes));
        payload.insert(payload.end(), data, data + size);

        const int64_t pcr = pts90 - 45000;  // only has to be steady and not after the decode time
        size_t off = 0;
        bool first = true;
        while (off < payload.size()) {
            uint8_t pkt[188];
            std::memset(pkt, 0xff, sizeof(pkt));
            pkt[0] = 0x47;
            pkt[1] = static_cast<uint8_t>((first ? 0x40 : 0x00) | (kVideoPid >> 8));
            pkt[2] = kVideoPid & 0xff;
            // The first packet of a frame carries a PCR (8 bytes of adaptation field); the last one is padded
            // with adaptation field stuffing so that it ends exactly at the packet boundary.
            const size_t reserved = first ? 8 : 0;
            const size_t take = std::min(payload.size() - off, 184 - reserved);
            const size_t af = 184 - take;  // adaptation field bytes including its length byte; 0 = none
            pkt[3] = static_cast<uint8_t>((af ? 0x30 : 0x10) | (cc_vid_++ & 0x0f));
            size_t pos = 4;
            if (af) {
                pkt[pos++] = static_cast<uint8_t>(af - 1);
                if (af > 1) {
                    pkt[pos++] = first ? static_cast<uint8_t>(0x10 | (keyframe ? 0x40 : 0)) : 0;
                    if (first) {
                        pkt[pos++] = static_cast<uint8_t>((pcr >> 25) & 0xff);
                        pkt[pos++] = static_cast<uint8_t>((pcr >> 17) & 0xff);
                        pkt[pos++] = static_cast<uint8_t>((pcr >> 9) & 0xff);
                        pkt[pos++] = static_cast<uint8_t>((pcr >> 1) & 0xff);
                        pkt[pos++] = static_cast<uint8_t>(((pcr & 1) << 7) | 0x7e);
                        pkt[pos++] = 0;
                    }
                }
                pos = 4 + af;  // the rest of the adaptation field is 0xff stuffing, already in place
            }
            std::memcpy(pkt + pos, payload.data() + off, take);
            off += take;
            first = false;
            emit(pkt);
        }
        flush();
    }

private:
    static constexpr int kPmtPid = 0x1000;
    static constexpr int kVideoPid = 0x100;

    void emit(const uint8_t* pkt) { out_.insert(out_.end(), pkt, pkt + 188); }

    void flush()
    {
        q_.insert(q_.end(), out_.begin(), out_.end());
        out_.clear();
        pump();
        if (q_.size() - qoff_ > kMaxQueued)
            drain();  // downstream is far behind: wait for it rather than grow without bound
    }

    void write_section(int pid, uint8_t& cc, const uint8_t* section, size_t len)
    {
        uint8_t pkt[188];
        std::memset(pkt, 0xff, sizeof(pkt));
        pkt[0] = 0x47;
        pkt[1] = static_cast<uint8_t>(0x40 | (pid >> 8));
        pkt[2] = pid & 0xff;
        pkt[3] = static_cast<uint8_t>(0x10 | (cc++ & 0x0f));
        pkt[4] = 0;  // pointer field
        std::memcpy(pkt + 5, section, len);
        emit(pkt);
    }

    void write_psi()
    {
        uint8_t pat[16] = {0x00, 0xb0, 13, 0x00, 0x01, 0xc1, 0, 0, 0x00, 0x01,
                           static_cast<uint8_t>(0xe0 | (kPmtPid >> 8)), static_cast<uint8_t>(kPmtPid & 0xff)};
        uint32_t crc = crc32_mpeg(pat, 12);
        pat[12] = static_cast<uint8_t>(crc >> 24);
        pat[13] = static_cast<uint8_t>(crc >> 16);
        pat[14] = static_cast<uint8_t>(crc >> 8);
        pat[15] = static_cast<uint8_t>(crc);
        write_section(0, cc_pat_, pat, sizeof(pat));

        uint8_t pmt[21] = {0x02, 0xb0, 18, 0x00, 0x01, 0xc1, 0, 0,
                           static_cast<uint8_t>(0xe0 | (kVideoPid >> 8)), static_cast<uint8_t>(kVideoPid & 0xff),  // PCR pid
                           0xf0, 0x00,  // no program info
                           0x1b,        // H.264
                           static_cast<uint8_t>(0xe0 | (kVideoPid >> 8)), static_cast<uint8_t>(kVideoPid & 0xff),
                           0xf0, 0x00};  // no ES info
        crc = crc32_mpeg(pmt, 17);
        pmt[17] = static_cast<uint8_t>(crc >> 24);
        pmt[18] = static_cast<uint8_t>(crc >> 16);
        pmt[19] = static_cast<uint8_t>(crc >> 8);
        pmt[20] = static_cast<uint8_t>(crc);
        write_section(kPmtPid, cc_pmt_, pmt, sizeof(pmt));
    }

    int fd_;
    static constexpr size_t kMaxQueued = 8u << 20;
    std::vector<uint8_t> out_, q_;
    size_t qoff_ = 0;
    uint8_t cc_pat_ = 0, cc_pmt_ = 0, cc_vid_ = 0;
    unsigned frames_ = 0;
};

// ---------------------------------------------------------------------------------------------
// Input: MPEG-TS on stdin. The first video stream in it is cut into its pictures (one PES packet each, which
// is how ffmpeg and the GoPro write it) together with the presentation time the camera gave them.
// ---------------------------------------------------------------------------------------------

struct Picture {
    std::vector<uint8_t> data;
    int64_t pts90 = 0;
};

class Input {
public:
    virtual ~Input() = default;
    virtual void feed(const uint8_t* d, size_t n) = 0;
    // Input went quiet or ended: the picture being assembled is complete.
    virtual void flush() = 0;
    // Called every turn of the main loop: a source that keeps a steady rate by itself can add pictures here.
    virtual void tick() {}
    std::deque<Picture> ready;
};

class TsDemux : public Input {
public:
    explicit TsDemux(bool h264) : h264_(h264) {}

    void feed(const uint8_t* d, size_t n) override
    {
        buf_.insert(buf_.end(), d, d + n);
        size_t pos = 0;
        while (buf_.size() - pos >= 188) {
            if (buf_[pos] != 0x47) {
                ++pos;  // lost sync: look for the next packet start
                continue;
            }
            packet(&buf_[pos]);
            pos += 188;
        }
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<long>(pos));
    }

    void flush() override { emit(); }

private:
    void packet(const uint8_t* p)
    {
        const int pid = ((p[1] & 0x1f) << 8) | p[2];
        const bool start = (p[1] & 0x40) != 0;
        const int afc = (p[3] >> 4) & 3;
        size_t off = 4;
        if (afc & 2)
            off += 1u + p[4];
        if (!(afc & 1) || off >= 188)
            return;
        const uint8_t* pl = p + off;
        const size_t len = 188 - off;
        if (video_pid_ < 0) {
            if (start && len >= 4 && pl[0] == 0 && pl[1] == 0 && pl[2] == 1 && pl[3] >= 0xe0 && pl[3] <= 0xef)
                video_pid_ = pid;
            else
                return;
        }
        if (pid != video_pid_)
            return;
        if (start) {
            emit();
            if (len < 9 || pl[0] != 0 || pl[1] != 0 || pl[2] != 1)
                return;
            const size_t header = 9u + pl[8];
            if (header > len)
                return;
            if ((pl[7] & 0x80) && pl[8] >= 5) {
                pts_ = (static_cast<int64_t>(pl[9] & 0x0e) << 29) | (static_cast<int64_t>(pl[10]) << 22) |
                       (static_cast<int64_t>(pl[11] & 0xfe) << 14) | (static_cast<int64_t>(pl[12]) << 7) | (pl[13] >> 1);
                have_pts_ = true;
            }
            cur_.insert(cur_.end(), pl + header, pl + len);
            open_ = true;
        } else if (open_) {
            cur_.insert(cur_.end(), pl, pl + len);
        }
    }

    // H.264 pictures before the first keyframe (or parameter set) are of no use to a decoder.
    bool usable(const std::vector<uint8_t>& d) const
    {
        if (!h264_)
            return true;
        for (size_t i = 0; i + 3 < d.size(); ++i) {
            if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
                const int type = d[i + 3] & 0x1f;
                if (type == 5 || type == 7)
                    return true;
            }
        }
        return false;
    }

    void emit()
    {
        if (open_ && have_pts_ && !cur_.empty()) {
            if (synced_ || usable(cur_)) {
                synced_ = true;
                Picture pic;
                pic.data = std::move(cur_);
                pic.pts90 = pts_;
                ready.push_back(std::move(pic));
            }
        }
        cur_ = std::vector<uint8_t>();
        open_ = false;
    }

    bool h264_;
    std::vector<uint8_t> buf_;
    std::vector<uint8_t> cur_;
    int video_pid_ = -1;
    bool open_ = false, have_pts_ = false, synced_ = false;
    int64_t pts_ = 0;
};

// Motion JPEG as ffmpeg writes it with -f mjpeg: JPEG after JPEG, each starting with FF D8 FF and ending with
// FF D9. There are no timestamps in it, so a picture is stamped with the time it arrived, kept on a regular
// grid of the nominal frame rate when it is close to it (a camera delivers at a steady pace; the pipe adds
// a little jitter).
class MjpegInput : public Input {
public:
    // fps: the rate of the result; in_fps: the rate the camera delivers (at least fps): the surplus is dropped evenly.
    MjpegInput(int fps, int in_fps)
        : step_(90000 / fps), out_fps_(fps), in_fps_(std::max(in_fps, fps)), acc_(std::max(in_fps, fps))
    {
    }

    void feed(const uint8_t* d, size_t n) override
    {
        buf_.insert(buf_.end(), d, d + n);
        for (;;) {
            const size_t s0 = find_soi(0);
            if (s0 == npos) {
                buf_.clear();
                return;
            }
            const size_t s1 = find_soi(s0 + 2);
            if (s1 == npos) {
                buf_.erase(buf_.begin(), buf_.begin() + static_cast<long>(s0));
                return;
            }
            push(std::vector<uint8_t>(buf_.begin() + static_cast<long>(s0), buf_.begin() + static_cast<long>(s1)));
            buf_.erase(buf_.begin(), buf_.begin() + static_cast<long>(s1));
        }
    }
    // A camera that stalls (USB trouble, auto exposure at low light) leaves slots of the frame-rate grid empty. Like
    // ffmpeg's constant frame rate mode this fills them with the last picture, so that the stream goes on at a
    // steady rate; for at most 10 seconds after the last real picture (then the stream is stale, not slow).
    void tick() override
    {
        if (last_jpeg_.empty() || t_ref_ < 0)
            return;
        const double now = mono_sec();
        if (now - last_real_ > 10.0)
            return;
        const double slot_now = (now - t_ref_) * 90000.0 / static_cast<double>(step_);
        for (int n = 0; n < 4 && slot_now >= static_cast<double>(last_ + 1) + 1.0; ++n) {
            ++last_;
            Picture pic;
            pic.data = last_jpeg_;
            pic.pts90 = last_ * step_;
            ready.push_back(std::move(pic));
        }
    }
    void flush() override
    {
        // A frame that ends in FF D9 is complete even when no next one has started yet.
        const size_t s0 = find_soi(0);
        const size_t n = buf_.size();
        if (s0 != npos && n > s0 + 4 && buf_[n - 2] == 0xff && buf_[n - 1] == 0xd9) {
            push(std::vector<uint8_t>(buf_.begin() + static_cast<long>(s0), buf_.end()));
            buf_.clear();
        }
    }

private:
    // The JPEG standard's default Huffman tables (Annex K): a UVC webcam leaves them out of its frames, as the
    // format allows, and every decoder is expected to know them. The hardware decoder does not, so they are put in.
    static const std::vector<uint8_t>& default_dht()
    {
        static const std::vector<uint8_t> t = {
    0xff, 0xc4, 0x01, 0xa2, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a,
    0x0b, 0x01, 0x00, 0x03, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x10, 0x00,
    0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05, 0x05, 0x04, 0x04, 0x00, 0x00, 0x01, 0x7d, 0x01,
    0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22,
    0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24,
    0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29,
    0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a,
    0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a,
    0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a,
    0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8,
    0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6,
    0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3,
    0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9,
    0xfa, 0x11, 0x00, 0x02, 0x01, 0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00, 0x01,
    0x02, 0x77, 0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07,
    0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33,
    0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19,
    0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46,
    0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66,
    0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85,
    0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3,
    0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba,
    0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8,
    0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6,
    0xf7, 0xf8, 0xf9, 0xfa
        };
        return t;
    }
    // Whether the headers (up to the scan) of this JPEG already hold a DHT segment.
    static bool has_dht(const std::vector<uint8_t>& j)
    {
        size_t i = 2;
        while (i + 4 <= j.size() && j[i] == 0xff) {
            const uint8_t m = j[i + 1];
            if (m == 0xc4)
                return true;
            if (m == 0xda)
                return false;
            i += 2u + ((static_cast<size_t>(j[i + 2]) << 8) | j[i + 3]);
        }
        return false;
    }

    void push(std::vector<uint8_t>&& jpeg)
    {
        if (!keep())
            return;
        if (!has_dht(jpeg))
            jpeg.insert(jpeg.begin() + 2, default_dht().begin(), default_dht().end());
        emit(std::move(jpeg));
    }

protected:
    // A camera faster than the output: drop evenly.
    bool keep()
    {
        acc_ += out_fps_;
        if (acc_ < in_fps_)
            return false;
        acc_ -= in_fps_;
        return true;
    }
    std::vector<uint8_t> buf_;

    void emit(std::vector<uint8_t>&& jpeg)
    {
        if (t_ref_ < 0)
            t_ref_ = mono_sec();
        // The arrival time, put on the grid of the nominal frame rate: the nearest slot, and never one that
        // has been used. A camera that sends fewer pictures leaves slots empty; the pipe's jitter does not show.
        int64_t slot = static_cast<int64_t>(std::llround((mono_sec() - t_ref_) * 90000.0 / static_cast<double>(step_)));
        if (slot <= last_)
            slot = last_ + 1;
        last_ = slot;
        last_real_ = mono_sec();
        const int64_t t = slot * step_;
        last_jpeg_ = jpeg;
        Picture pic;
        pic.data = std::move(jpeg);
        pic.pts90 = t;
        ready.push_back(std::move(pic));
    }
    size_t find_soi(size_t from) const
    {
        for (size_t i = from; i + 2 < buf_.size(); ++i)
            if (buf_[i] == 0xff && buf_[i + 1] == 0xd8 && buf_[i + 2] == 0xff)
                return i;
        return npos;
    }
    static constexpr size_t npos = static_cast<size_t>(-1);
    double t_ref_ = -1;
    int64_t last_ = -1;
    int64_t step_;
    int out_fps_, in_fps_, acc_;
    std::vector<uint8_t> last_jpeg_;
    double last_real_ = 0;
};

// Uncompressed pictures of a fixed size (a webcam that has no MJPEG, or a camera that is read raw): they go to the
// image processor, which converts the colour format and scales. Timing is the same as for MJPEG.
class RawInput : public MjpegInput {
public:
    RawInput(size_t frame_bytes, int fps, int in_fps) : MjpegInput(fps, in_fps), bytes_(frame_bytes) {}
    void feed(const uint8_t* d, size_t n) override
    {
        buf_.insert(buf_.end(), d, d + n);
        while (buf_.size() >= bytes_) {
            std::vector<uint8_t> frame(buf_.begin(), buf_.begin() + static_cast<long>(bytes_));
            buf_.erase(buf_.begin(), buf_.begin() + static_cast<long>(bytes_));
            if (keep())
                emit(std::move(frame));
        }
    }
    void flush() override {}

private:
    size_t bytes_;
};

// ---------------------------------------------------------------------------------------------
// The two hardware codecs.
// ---------------------------------------------------------------------------------------------

struct Options {
    std::string codec = "h264";
    int width = 0, height = 0;
    int fps = 25;
    int in_fps = 0;  // MJPEG: the camera's rate when it is higher than fps (0 = same)
    int bitrate_kbps = 2500;
    int gop = 0;
    int udp_port = 0;  // read MPEG-TS from this UDP port instead of stdin
    int out_width = 0, out_height = 0;  // size of the result; 0 = as the input. A different size goes through the ISP
    std::string isp = "/dev/video12";
    bool rotate180 = false;  // turn the picture upside down (in the ISP)
    std::string pix = "yuyv422";  // codec raw: colour format of the pictures on stdin
    std::string decoder = "/dev/video10";
    std::string encoder = "/dev/video11";
};

struct Mapped {
    void* start = nullptr;
    size_t length = 0;
    int dmabuf = -1;  // exported fd (decoded pictures only)
};

constexpr uint32_t kDecIn = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;   // compressed input of the decoder
constexpr uint32_t kDecOut = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;  // decoded pictures
constexpr uint32_t kEncIn = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;    // raw pictures into the encoder
constexpr uint32_t kEncOut = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;  // H.264 out

struct Plane1 {
    v4l2_buffer b;
    v4l2_plane p[VIDEO_MAX_PLANES];
    Plane1(uint32_t type, uint32_t memory, unsigned index = 0)
    {
        std::memset(&b, 0, sizeof(b));
        std::memset(p, 0, sizeof(p));
        b.type = type;
        b.memory = memory;
        b.index = index;
        b.m.planes = p;
        b.length = 1;
    }
};

class Recoder {
public:
    explicit Recoder(const Options& o) : opt_(o), ts_(1) {}
    int run();

private:
    // --- setup
    void open_decoder();
    void picture_size_known();
    void open_isp();
    void open_encoder();
    void map_buffers(int fd, uint32_t type, unsigned count, std::vector<Mapped>& out, bool export_dma);
    void set_ctrl(int fd, uint32_t id, int32_t value, const char* name);
    void request_buffers(int fd, uint32_t type, uint32_t memory, unsigned& count);

    // --- running
    void feed_decoder();
    void handle_decoder_events();
    void restart_capture();
    void dequeue_all();
    void write_encoded(const v4l2_buffer& b, const v4l2_plane& pl);

    Options opt_;
    TsWriter ts_;
    int dec_ = -1, enc_ = -1, isp_ = -1;
    bool raw() const { return opt_.codec == "raw"; }
    void feed_isp();
    std::vector<Mapped> isp_in_;       // raw input mode: pictures written by us, read by the ISP
    std::vector<unsigned> isp_in_free_;
    uint32_t raw_fourcc_ = 0;
    size_t raw_bytes_ = 0;
    std::vector<Mapped> isp_out_;      // ISP results (scaled / converted pictures), exported as dma-bufs
    v4l2_pix_format_mplane enc_fmt_{}; // layout of what the encoder is given (decoder or ISP output)
    std::vector<Mapped> dec_in_;       // compressed buffers going into the decoder
    std::vector<unsigned> dec_in_free_;
    std::vector<Mapped> pics_;         // decoded pictures, exported as dma-bufs
    std::vector<Mapped> enc_out_;      // encoded H.264
    bool encoder_ready_ = false;
    unsigned enc_pics_ = 0;  // picture buffers the encoder was set up for
    v4l2_pix_format_mplane pic_fmt_{};

    std::deque<Picture> pending_;  // pictures waiting for a decoder input buffer
    int64_t t0_ = -1;        // 90 kHz time of the first picture
    int64_t last_out_ = -1;  // 90 kHz time of the last frame written
    unsigned long in_pictures_ = 0, out_frames_ = 0;
    bool eof_ = false;
    unsigned long dbg_in_back_ = 0, dbg_dec_out_ = 0;
};

void Recoder::set_ctrl(int fd, uint32_t id, int32_t value, const char* name)
{
    v4l2_control c{};
    c.id = id;
    c.value = value;
    if (xioctl(fd, VIDIOC_S_CTRL, &c) < 0)
        std::fprintf(stderr, "zerocast-recode: warning: cannot set %s: %s\n", name, std::strerror(errno));
}

void Recoder::request_buffers(int fd, uint32_t type, uint32_t memory, unsigned& count)
{
    v4l2_requestbuffers rb{};
    rb.count = count;
    rb.type = type;
    rb.memory = memory;
    if (xioctl(fd, VIDIOC_REQBUFS, &rb) < 0)
        die("VIDIOC_REQBUFS");
    count = rb.count;
}

void Recoder::map_buffers(int fd, uint32_t type, unsigned count, std::vector<Mapped>& out, bool export_dma)
{
    out.assign(count, Mapped());
    for (unsigned i = 0; i < count; ++i) {
        Plane1 q(type, V4L2_MEMORY_MMAP, i);
        if (xioctl(fd, VIDIOC_QUERYBUF, &q.b) < 0)
            die("VIDIOC_QUERYBUF");
        out[i].length = q.p[0].length;
        out[i].start = mmap(nullptr, q.p[0].length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, q.p[0].m.mem_offset);
        if (out[i].start == MAP_FAILED)
            die("mmap");
        if (export_dma) {
            v4l2_exportbuffer eb{};
            eb.type = type;
            eb.index = i;
            eb.plane = 0;
            eb.flags = O_CLOEXEC | O_RDWR;
            if (xioctl(fd, VIDIOC_EXPBUF, &eb) < 0)
                die("VIDIOC_EXPBUF");
            out[i].dmabuf = eb.fd;
        }
    }
}

void Recoder::open_decoder()
{
    dec_ = ::open(opt_.decoder.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (dec_ < 0)
        die("cannot open the hardware decoder");
    v4l2_capability cap{};
    if (xioctl(dec_, VIDIOC_QUERYCAP, &cap) < 0 || !(cap.device_caps & V4L2_CAP_VIDEO_M2M_MPLANE))
        die("the decoder device is not a multiplanar mem2mem device");

    v4l2_event_subscription sub{};
    sub.type = V4L2_EVENT_SOURCE_CHANGE;
    if (xioctl(dec_, VIDIOC_SUBSCRIBE_EVENT, &sub) < 0)
        die("subscribe to decoder events");

    v4l2_format f{};
    f.type = kDecIn;
    f.fmt.pix_mp.pixelformat = opt_.codec == "mjpeg" ? V4L2_PIX_FMT_MJPEG : V4L2_PIX_FMT_H264;
    f.fmt.pix_mp.width = static_cast<uint32_t>(opt_.width);
    f.fmt.pix_mp.height = static_cast<uint32_t>(opt_.height);
    f.fmt.pix_mp.num_planes = 1;
    f.fmt.pix_mp.plane_fmt[0].sizeimage = 1u << 20;
    if (xioctl(dec_, VIDIOC_S_FMT, &f) < 0)
        die("set decoder input format");

    unsigned n = 6;
    request_buffers(dec_, kDecIn, V4L2_MEMORY_MMAP, n);
    map_buffers(dec_, kDecIn, n, dec_in_, false);
    for (unsigned i = 0; i < n; ++i)
        dec_in_free_.push_back(i);
    uint32_t type = kDecIn;
    if (xioctl(dec_, VIDIOC_STREAMON, &type) < 0)
        die("start decoder input");
}

// Set up the decoder's output buffers and the encoder around exactly the same picture layout, so that the same
// memory can be handed from one to the other.
void Recoder::picture_size_known()
{
    v4l2_format f{};
    f.type = kDecOut;
    if (xioctl(dec_, VIDIOC_G_FMT, &f) < 0)
        die("read decoder output format");
    f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_YUV420;  // I420, which both codecs share
    if (xioctl(dec_, VIDIOC_S_FMT, &f) < 0)
        die("set decoder output format");
    if (xioctl(dec_, VIDIOC_G_FMT, &f) < 0)
        die("read decoder output format");
    pic_fmt_ = f.fmt.pix_mp;
    note("decoder pictures %ux%u stride %u size %u", pic_fmt_.width, pic_fmt_.height,
         pic_fmt_.plane_fmt[0].bytesperline, pic_fmt_.plane_fmt[0].sizeimage);
    if (static_cast<int>(pic_fmt_.width) < opt_.width || static_cast<int>(pic_fmt_.height) < opt_.height) {
        std::fprintf(stderr, "zerocast-recode: the stream is %ux%u, not %dx%d\n", pic_fmt_.width, pic_fmt_.height,
                     opt_.width, opt_.height);
        std::exit(1);
    }

    v4l2_control min{};
    min.id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE;
    // JPEG pictures stand alone, so a few are enough. For H.264 the decoder says how many it must hold (reordering);
    // two more are in flight to the image processor / encoder. Before the stream is known it may say nothing.
    // (Measured on the Pi: MJPEG stalls with 4 and now and then with 6 - the encoder keeps some pictures back; 8 is steady. 8 = 11 MB at 720p.)
    unsigned want = 8;
    if (xioctl(dec_, VIDIOC_G_CTRL, &min) == 0 && min.value > 0)
        want = std::max<unsigned>(want, static_cast<unsigned>(min.value) + 2);
    note("decoder minimum %d pictures, using %u", min.value, want);
    request_buffers(dec_, kDecOut, V4L2_MEMORY_MMAP, want);
    map_buffers(dec_, kDecOut, want, pics_, true);
    if (opt_.out_width <= 0) {
        opt_.out_width = opt_.width;
        opt_.out_height = opt_.height;
    }
    if (opt_.out_width != opt_.width || opt_.out_height != opt_.height || opt_.rotate180)
        open_isp();
    else
        enc_fmt_ = pic_fmt_;
    open_encoder();
    for (unsigned i = 0; i < want; ++i) {
        Plane1 q(kDecOut, V4L2_MEMORY_MMAP, i);
        if (xioctl(dec_, VIDIOC_QBUF, &q.b) < 0)
            die("queue decoder picture");
    }
    uint32_t type = kDecOut;
    if (xioctl(dec_, VIDIOC_STREAMON, &type) < 0)
        die("start decoder output");
    encoder_ready_ = true;
}

// The image sensor processor of the SoC (/dev/video12) scales and converts colour formats in hardware. Here it
// sits between the decoder and the encoder: decoded pictures go in by dma-buf and come out at the output size,
// again as dma-bufs for the encoder.
void Recoder::open_isp()
{
    isp_ = ::open(opt_.isp.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (isp_ < 0)
        die("cannot open the hardware image processor");

    v4l2_format in{};
    in.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    if (raw()) {
        in.fmt.pix_mp.pixelformat = raw_fourcc_;
    } else {
        in.fmt.pix_mp = pic_fmt_;  // what the decoder writes
    }
    in.fmt.pix_mp.width = static_cast<uint32_t>(opt_.width);
    in.fmt.pix_mp.height = static_cast<uint32_t>(opt_.height);
    in.fmt.pix_mp.num_planes = 1;
    if (xioctl(isp_, VIDIOC_S_FMT, &in) < 0)
        die("set image processor input format");
    if (raw()) {
        if (in.fmt.pix_mp.plane_fmt[0].sizeimage != raw_bytes_) {
            std::fprintf(stderr, "zerocast-recode: the image processor wants %u bytes per picture, not %zu\n",
                         in.fmt.pix_mp.plane_fmt[0].sizeimage, raw_bytes_);
            std::exit(1);
        }
    } else if (in.fmt.pix_mp.plane_fmt[0].bytesperline != pic_fmt_.plane_fmt[0].bytesperline) {
        std::fprintf(stderr, "zerocast-recode: the image processor wants a different picture layout (stride %u vs %u)\n",
                     in.fmt.pix_mp.plane_fmt[0].bytesperline, pic_fmt_.plane_fmt[0].bytesperline);
        std::exit(1);
    }

    v4l2_format out{};
    out.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    out.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_YUV420;
    out.fmt.pix_mp.width = static_cast<uint32_t>(opt_.out_width);
    out.fmt.pix_mp.height = static_cast<uint32_t>(opt_.out_height);
    out.fmt.pix_mp.num_planes = 1;
    if (xioctl(isp_, VIDIOC_S_FMT, &out) < 0)
        die("set image processor output format");
    if (xioctl(isp_, VIDIOC_G_FMT, &out) < 0)
        die("read image processor output format");
    enc_fmt_ = out.fmt.pix_mp;
    if (opt_.rotate180) {
        set_ctrl(isp_, V4L2_CID_HFLIP, 1, "horizontal flip");
        set_ctrl(isp_, V4L2_CID_VFLIP, 1, "vertical flip");
    }
    note("image processor: %dx%d -> %ux%u stride %u", opt_.width, opt_.height, enc_fmt_.width, enc_fmt_.height,
         enc_fmt_.plane_fmt[0].bytesperline);

    if (raw()) {
        unsigned n_raw = 4;
        request_buffers(isp_, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, V4L2_MEMORY_MMAP, n_raw);
        map_buffers(isp_, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, n_raw, isp_in_, false);
        for (unsigned i = 0; i < n_raw; ++i)
            isp_in_free_.push_back(i);
    } else {
        unsigned n_in = static_cast<unsigned>(pics_.size());
        request_buffers(isp_, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, V4L2_MEMORY_DMABUF, n_in);
    }
    unsigned n_out = 4;
    request_buffers(isp_, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, V4L2_MEMORY_MMAP, n_out);
    map_buffers(isp_, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, n_out, isp_out_, true);
}

void Recoder::open_encoder()
{
    enc_ = ::open(opt_.encoder.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (enc_ < 0)
        die("cannot open the hardware encoder");

    v4l2_format out{};
    out.type = kEncOut;
    out.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
    out.fmt.pix_mp.width = static_cast<uint32_t>(opt_.out_width);
    out.fmt.pix_mp.height = static_cast<uint32_t>(opt_.out_height);
    out.fmt.pix_mp.num_planes = 1;
    out.fmt.pix_mp.plane_fmt[0].sizeimage = 1u << 20;
    if (xioctl(enc_, VIDIOC_S_FMT, &out) < 0)
        die("set encoder output format");

    v4l2_format in{};
    in.type = kEncIn;
    in.fmt.pix_mp = enc_fmt_;  // exactly the layout the decoder (or image processor) writes
    in.fmt.pix_mp.width = static_cast<uint32_t>(opt_.out_width);
    in.fmt.pix_mp.height = static_cast<uint32_t>(opt_.out_height);
    in.fmt.pix_mp.num_planes = 1;
    if (xioctl(enc_, VIDIOC_S_FMT, &in) < 0)
        die("set encoder input format");
    if (in.fmt.pix_mp.plane_fmt[0].bytesperline != enc_fmt_.plane_fmt[0].bytesperline ||
        in.fmt.pix_mp.plane_fmt[0].sizeimage > enc_fmt_.plane_fmt[0].sizeimage) {
        std::fprintf(stderr, "zerocast-recode: the encoder wants a different picture layout (stride %u vs %u)\n",
                     in.fmt.pix_mp.plane_fmt[0].bytesperline, enc_fmt_.plane_fmt[0].bytesperline);
        std::exit(1);
    }

    v4l2_streamparm sp{};
    sp.type = kEncIn;
    sp.parm.output.timeperframe.numerator = 1;
    sp.parm.output.timeperframe.denominator = static_cast<uint32_t>(opt_.fps);
    xioctl(enc_, VIDIOC_S_PARM, &sp);

    set_ctrl(enc_, V4L2_CID_MPEG_VIDEO_BITRATE, opt_.bitrate_kbps * 1000, "bitrate");
    set_ctrl(enc_, V4L2_CID_MPEG_VIDEO_H264_I_PERIOD, opt_.gop > 0 ? opt_.gop : opt_.fps * 2, "keyframe interval");
    set_ctrl(enc_, V4L2_CID_MPEG_VIDEO_REPEAT_SEQ_HEADER, 1, "repeat sequence header");

    enc_pics_ = static_cast<unsigned>(pics_.size());
    const unsigned n_src = isp_ >= 0 ? static_cast<unsigned>(isp_out_.size()) : enc_pics_;
    unsigned n_in = n_src;
    request_buffers(enc_, kEncIn, V4L2_MEMORY_DMABUF, n_in);
    if (n_in < n_src) {
        std::fprintf(stderr, "zerocast-recode: the encoder only accepts %u input buffers\n", n_in);
        std::exit(1);
    }
    unsigned n_out = 4;
    request_buffers(enc_, kEncOut, V4L2_MEMORY_MMAP, n_out);
    map_buffers(enc_, kEncOut, n_out, enc_out_, false);
    for (unsigned i = 0; i < n_out; ++i) {
        Plane1 q(kEncOut, V4L2_MEMORY_MMAP, i);
        if (xioctl(enc_, VIDIOC_QBUF, &q.b) < 0)
            die("queue encoder output buffer");
    }
    uint32_t t1 = kEncIn, t2 = kEncOut;
    if (xioctl(enc_, VIDIOC_STREAMON, &t1) < 0 || xioctl(enc_, VIDIOC_STREAMON, &t2) < 0)
        die("start the encoder");
    if (isp_ >= 0) {
        for (unsigned i = 0; i < isp_out_.size(); ++i) {
            Plane1 q(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, V4L2_MEMORY_MMAP, i);
            if (xioctl(isp_, VIDIOC_QBUF, &q.b) < 0)
                die("queue image processor output buffer");
        }
        uint32_t i1 = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, i2 = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        if (xioctl(isp_, VIDIOC_STREAMON, &i1) < 0 || xioctl(isp_, VIDIOC_STREAMON, &i2) < 0)
            die("start the image processor");
    }
}

void Recoder::feed_isp()
{
    while (!pending_.empty() && !isp_in_free_.empty()) {
        Picture& pic = pending_.front();
        const unsigned idx = isp_in_free_.back();
        isp_in_free_.pop_back();
        std::memcpy(isp_in_[idx].start, pic.data.data(), std::min(pic.data.size(), isp_in_[idx].length));
        Plane1 q(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, V4L2_MEMORY_MMAP, idx);
        q.p[0].bytesused = static_cast<uint32_t>(raw_bytes_);
        q.b.timestamp.tv_sec = static_cast<time_t>(pic.pts90 / 90000);
        q.b.timestamp.tv_usec = static_cast<suseconds_t>((pic.pts90 % 90000) * 1000000 / 90000);
        if (xioctl(isp_, VIDIOC_QBUF, &q.b) < 0)
            die("queue picture to the image processor");
        ++in_pictures_;
        pending_.pop_front();
    }
}

void Recoder::feed_decoder()
{
    if (raw()) {
        feed_isp();
        return;
    }
    while (!pending_.empty() && !dec_in_free_.empty()) {
        Picture& pic = pending_.front();
        const unsigned idx = dec_in_free_.back();
        if (pic.data.size() > dec_in_[idx].length) {
            std::fprintf(stderr, "zerocast-recode: dropping a %zu byte picture (buffer is %zu)\n", pic.data.size(),
                         dec_in_[idx].length);
            pending_.pop_front();
            continue;
        }
        dec_in_free_.pop_back();
        std::memcpy(dec_in_[idx].start, pic.data.data(), pic.data.size());
        Plane1 q(kDecIn, V4L2_MEMORY_MMAP, idx);
        q.p[0].bytesused = static_cast<uint32_t>(pic.data.size());
        // The camera's time travels with the picture through both codecs as the buffer timestamp (microseconds).
        q.b.timestamp.tv_sec = static_cast<time_t>(pic.pts90 / 90000);
        q.b.timestamp.tv_usec = static_cast<suseconds_t>((pic.pts90 % 90000) * 1000000 / 90000);
        if (xioctl(dec_, VIDIOC_QBUF, &q.b) < 0)
            die("queue decoder input");
        ++in_pictures_;
        pending_.pop_front();
    }
}

void Recoder::handle_decoder_events()
{
    for (;;) {
        v4l2_event ev{};
        if (xioctl(dec_, VIDIOC_DQEVENT, &ev) < 0)
            return;
        if (ev.type == V4L2_EVENT_SOURCE_CHANGE)
            restart_capture();
    }
}

// The decoder has parsed the stream's headers (a camera's stream usually reports a change at its first keyframe,
// even when the size is what we set up): it wants its picture queue built again before it delivers anything.
void Recoder::restart_capture()
{
    uint32_t type = kDecOut;
    xioctl(dec_, VIDIOC_STREAMOFF, &type);
    for (Mapped& m : pics_) {
        if (m.dmabuf >= 0)
            ::close(m.dmabuf);
        if (m.start && m.start != MAP_FAILED)
            munmap(m.start, m.length);
    }
    pics_.clear();
    unsigned zero = 0;
    request_buffers(dec_, kDecOut, V4L2_MEMORY_MMAP, zero);

    v4l2_format f{};
    f.type = kDecOut;
    if (xioctl(dec_, VIDIOC_G_FMT, &f) < 0)
        die("read decoder output format");
    if (f.fmt.pix_mp.width != pic_fmt_.width || f.fmt.pix_mp.height != pic_fmt_.height) {
        std::fprintf(stderr, "zerocast-recode: the stream is %ux%u, not %ux%u\n", f.fmt.pix_mp.width,
                     f.fmt.pix_mp.height, pic_fmt_.width, pic_fmt_.height);
        std::exit(1);
    }
    f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_YUV420;
    if (xioctl(dec_, VIDIOC_S_FMT, &f) < 0)
        die("set decoder output format");
    if (xioctl(dec_, VIDIOC_G_FMT, &f) < 0)
        die("read decoder output format");
    if (f.fmt.pix_mp.plane_fmt[0].bytesperline != pic_fmt_.plane_fmt[0].bytesperline) {
        std::fprintf(stderr, "zerocast-recode: the decoder changed its picture layout\n");
        std::exit(1);
    }

    v4l2_control min{};
    min.id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE;
    unsigned want = static_cast<unsigned>(enc_pics_);
    if (xioctl(dec_, VIDIOC_G_CTRL, &min) == 0 && min.value > 0)
        want = std::min<unsigned>(want, std::max<unsigned>(static_cast<unsigned>(min.value) + 2, 6u));
    request_buffers(dec_, kDecOut, V4L2_MEMORY_MMAP, want);
    map_buffers(dec_, kDecOut, want, pics_, true);
    for (unsigned i = 0; i < want; ++i) {
        Plane1 q(kDecOut, V4L2_MEMORY_MMAP, i);
        if (xioctl(dec_, VIDIOC_QBUF, &q.b) < 0)
            die("queue decoder picture");
    }
    if (xioctl(dec_, VIDIOC_STREAMON, &type) < 0)
        die("start decoder output");
    note("decoder output rebuilt: %u pictures (decoder wants at least %d)", want, min.value);
}

void Recoder::write_encoded(const v4l2_buffer& b, const v4l2_plane& pl)
{
    if (pl.bytesused == 0)
        return;
    const int64_t t = static_cast<int64_t>(b.timestamp.tv_sec) * 90000 +
                      static_cast<int64_t>(b.timestamp.tv_usec) * 90000 / 1000000;
    if (t0_ < 0)
        t0_ = t;
    int64_t pts = t - t0_ + 90000;  // start one second in, so that the decode time never goes below zero
    if (pts <= last_out_)
        pts = last_out_ + 1;  // never go backwards
    last_out_ = pts;
    ts_.write_frame(static_cast<const uint8_t*>(enc_out_[b.index].start), pl.bytesused, pts,
                    (b.flags & V4L2_BUF_FLAG_KEYFRAME) != 0);
    ++out_frames_;
}

void Recoder::dequeue_all()
{
    // Decoder input buffers the hardware has finished with.
    for (;;) {
        Plane1 q(kDecIn, V4L2_MEMORY_MMAP);
        if (xioctl(dec_, VIDIOC_DQBUF, &q.b) < 0)
            break;
        dec_in_free_.push_back(q.b.index);
        ++dbg_in_back_;
    }
    if (!encoder_ready_)
        return;
    // Decoded pictures: straight into the encoder, by file descriptor.
    for (;;) {
        Plane1 q(kDecOut, V4L2_MEMORY_MMAP);
        if (xioctl(dec_, VIDIOC_DQBUF, &q.b) < 0)
            break;
        const unsigned idx = q.b.index;
        ++dbg_dec_out_;
        if (q.p[0].bytesused == 0 || (q.b.flags & V4L2_BUF_FLAG_LAST)) {
            Plane1 back(kDecOut, V4L2_MEMORY_MMAP, idx);
            xioctl(dec_, VIDIOC_QBUF, &back.b);  // empty marker: give it back
            continue;
        }
        Plane1 e(isp_ >= 0 ? static_cast<uint32_t>(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) : kEncIn, V4L2_MEMORY_DMABUF, idx);
        e.p[0].m.fd = pics_[idx].dmabuf;
        e.p[0].length = static_cast<uint32_t>(pics_[idx].length);
        e.p[0].bytesused = q.p[0].bytesused;
        e.b.timestamp = q.b.timestamp;
        if (xioctl(isp_ >= 0 ? isp_ : enc_, VIDIOC_QBUF, &e.b) < 0)
            die(isp_ >= 0 ? "queue picture to the image processor" : "queue picture to the encoder");
    }
    if (isp_ >= 0) {
        // Pictures the image processor has read: back to the decoder.
        for (;;) {
            Plane1 q(V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, raw() ? V4L2_MEMORY_MMAP : V4L2_MEMORY_DMABUF);
            if (xioctl(isp_, VIDIOC_DQBUF, &q.b) < 0)
                break;
            if (raw()) {
                isp_in_free_.push_back(q.b.index);
                continue;
            }
            Plane1 back(kDecOut, V4L2_MEMORY_MMAP, q.b.index);
            if (xioctl(dec_, VIDIOC_QBUF, &back.b) < 0)
                die("return picture to the decoder");
        }
        // Converted pictures: on to the encoder.
        for (;;) {
            Plane1 q(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, V4L2_MEMORY_MMAP);
            if (xioctl(isp_, VIDIOC_DQBUF, &q.b) < 0)
                break;
            const unsigned j = q.b.index;
            if (q.p[0].bytesused == 0) {
                Plane1 back(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, V4L2_MEMORY_MMAP, j);
                xioctl(isp_, VIDIOC_QBUF, &back.b);
                continue;
            }
            Plane1 e(kEncIn, V4L2_MEMORY_DMABUF, j);
            e.p[0].m.fd = isp_out_[j].dmabuf;
            e.p[0].length = static_cast<uint32_t>(isp_out_[j].length);
            e.p[0].bytesused = q.p[0].bytesused;
            e.b.timestamp = q.b.timestamp;
            if (xioctl(enc_, VIDIOC_QBUF, &e.b) < 0)
                die("queue picture to the encoder");
        }
    }
    // Pictures the encoder has taken: their memory may be used again.
    for (;;) {
        Plane1 q(kEncIn, V4L2_MEMORY_DMABUF);
        if (xioctl(enc_, VIDIOC_DQBUF, &q.b) < 0)
            break;
        if (isp_ >= 0) {
            Plane1 back(V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, V4L2_MEMORY_MMAP, q.b.index);
            if (xioctl(isp_, VIDIOC_QBUF, &back.b) < 0)
                die("return picture to the image processor");
        } else {
            Plane1 back(kDecOut, V4L2_MEMORY_MMAP, q.b.index);
            if (xioctl(dec_, VIDIOC_QBUF, &back.b) < 0)
                die("return picture to the decoder");
        }
    }
    // Encoded frames.
    for (;;) {
        Plane1 q(kEncOut, V4L2_MEMORY_MMAP);
        if (xioctl(enc_, VIDIOC_DQBUF, &q.b) < 0)
            break;
        write_encoded(q.b, q.p[0]);
        Plane1 back(kEncOut, V4L2_MEMORY_MMAP, q.b.index);
        xioctl(enc_, VIDIOC_QBUF, &back.b);
    }
}

int Recoder::run()
{
    if (raw()) {
        // No decoder: pictures go straight to the image processor, which converts them to I420 for the encoder.
        const std::string& f = opt_.pix;
        raw_fourcc_ = f == "yuyv422" ? V4L2_PIX_FMT_YUYV : f == "uyvy422" ? V4L2_PIX_FMT_UYVY
                    : f == "nv12" ? V4L2_PIX_FMT_NV12 : V4L2_PIX_FMT_YUV420;
        const size_t px = static_cast<size_t>(opt_.width) * static_cast<size_t>(opt_.height);
        raw_bytes_ = (f == "yuyv422" || f == "uyvy422") ? px * 2 : px * 3 / 2;
        if (opt_.out_width <= 0) {
            opt_.out_width = opt_.width;
            opt_.out_height = opt_.height;
        }
        open_isp();
        open_encoder();
        encoder_ready_ = true;
    } else {
        open_decoder();
        // The decoder only starts once its output is running, so the output is set up at the size we were told the
        // stream has (the hardware reports a different size by event, which ends the run).
        picture_size_known();
    }

    std::unique_ptr<Input> input;
    if (raw())
        input = std::make_unique<RawInput>(raw_bytes_, opt_.fps, opt_.in_fps > 0 ? opt_.in_fps : opt_.fps);
    else if (opt_.codec == "mjpeg")
        input = std::make_unique<MjpegInput>(opt_.fps, opt_.in_fps > 0 ? opt_.in_fps : opt_.fps);
    else
        input = std::make_unique<TsDemux>(true);

    int in_fd = STDIN_FILENO;
    if (opt_.udp_port > 0) {
        in_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (in_fd < 0)
            die("udp socket");
        int on = 1;
        setsockopt(in_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
        int rcv = 1 << 20;
        setsockopt(in_fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        a.sin_port = htons(static_cast<uint16_t>(opt_.udp_port));
        if (bind(in_fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) < 0)
            die("bind udp port");
    }
    const int flags = fcntl(in_fd, F_GETFL, 0);
    fcntl(in_fd, F_SETFL, flags | O_NONBLOCK);

    uint8_t chunk[188 * 256];
    double last_data = mono_sec();
    double eof_at = 0;
    double prev_loop = mono_sec();
    while (!g_stop) {
        const double loop_now = mono_sec();
        if (loop_now - prev_loop > 0.3)
            note("main loop was busy for %.2f s (blocked on the output?)", loop_now - prev_loop);
        prev_loop = loop_now;
        feed_decoder();

        pollfd p[4];
        int n = 0;
        int stdin_slot = -1, enc_slot = -1;
        if (!eof_ && pending_.size() < 4) {
            p[n] = {in_fd, POLLIN, 0};
            stdin_slot = n++;
        }
        const int dec_slot = n;
        p[n++] = {dec_, static_cast<short>(POLLIN | POLLOUT | POLLPRI), 0};
        if (enc_ >= 0) {
            enc_slot = n;
            p[n++] = {enc_, static_cast<short>(POLLIN | POLLOUT), 0};
        }
        (void)enc_slot;
        if (ts_.pending())
            p[n++] = {ts_.fd(), POLLOUT, 0};
        (void)dec_slot;
        poll(p, static_cast<nfds_t>(n), 20);
        ts_.pump();
        if (stdin_slot >= 0 && (p[stdin_slot].revents & (POLLIN | POLLHUP))) {
            const ssize_t r = ::read(in_fd, chunk, sizeof(chunk));
            if (r > 0) {
                if (mono_sec() - last_data > 0.3)
                    note("no input for %.2f s", mono_sec() - last_data);
                last_data = mono_sec();
                input->feed(chunk, static_cast<size_t>(r));
            } else if (r == 0) {
                eof_ = true;
                eof_at = mono_sec();
                input->flush();
            }
        } else if (!eof_ && mono_sec() - last_data > 0.03) {
            input->flush();  // quiet: the last picture is complete
        }
        input->tick();
        while (!input->ready.empty()) {
            pending_.push_back(std::move(input->ready.front()));
            input->ready.pop_front();
        }

        handle_decoder_events();
        dequeue_all();

        if (eof_ && pending_.empty() && mono_sec() - eof_at > 1.0)
            break;  // input ended; give the hardware a second to finish what it has
    }
    ts_.drain();
    note("%lu pictures in, %lu frames out (decoder: %lu inputs returned, %lu pictures out, %zu free in-buffers, %zu pending)", in_pictures_, out_frames_, dbg_in_back_, dbg_dec_out_, dec_in_free_.size(), pending_.size());
    return 0;
}

bool parse_size(const char* s, int& w, int& h)
{
    return std::sscanf(s, "%dx%d", &w, &h) == 2 && w >= 16 && h >= 16 && w <= 1920 && h <= 1088;
}

}  // namespace

int main(int argc, char** argv)
{
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool has = i + 1 < argc;
        if (a == "--codec" && has)
            o.codec = argv[++i];
        else if (a == "--size" && has) {
            if (!parse_size(argv[++i], o.width, o.height)) {
                std::fprintf(stderr, "zerocast-recode: bad --size\n");
                return 1;
            }
        } else if (a == "--fps" && has)
            o.fps = std::max(1, std::min(60, std::atoi(argv[++i])));
        else if (a == "--in-fps" && has)
            o.in_fps = std::max(1, std::min(120, std::atoi(argv[++i])));
        else if (a == "--bitrate" && has)
            o.bitrate_kbps = std::max(100, std::min(25000, std::atoi(argv[++i])));
        else if (a == "--gop" && has)
            o.gop = std::max(1, std::atoi(argv[++i]));
        else if (a == "--out-size" && has) {
            if (!parse_size(argv[++i], o.out_width, o.out_height)) {
                std::fprintf(stderr, "zerocast-recode: bad --out-size\n");
                return 1;
            }
        } else if (a == "--rotate180")
            o.rotate180 = true;
        else if (a == "--isp" && has)
            o.isp = argv[++i];
        else if (a == "--udp" && has)
            o.udp_port = std::atoi(argv[++i]);
        else if (a == "--decoder" && has)
            o.decoder = argv[++i];
        else if (a == "--encoder" && has)
            o.encoder = argv[++i];
        else if (a == "--pix" && has)
            o.pix = argv[++i];
        else if (a == "--verbose")
            g_verbose = true;
        else {
            std::fprintf(stderr,
                         "usage: zerocast-recode --codec h264|mjpeg|raw --size WxH [--pix yuyv422|uyvy422|nv12|yuv420p] [--fps N] [--in-fps N] [--bitrate KBPS] [--gop N]\n"
                         "       [--udp PORT] [--out-size WxH] [--rotate180] [--decoder DEV] [--encoder DEV] [--verbose]    (stdin or UDP: video, stdout: MPEG-TS)\n");
            return 1;
        }
    }
    if ((o.pix != "yuyv422" && o.pix != "uyvy422" && o.pix != "nv12" && o.pix != "yuv420p") ||
        (o.codec != "h264" && o.codec != "mjpeg" && o.codec != "raw") || o.width == 0) {
        std::fprintf(stderr, "zerocast-recode: --codec h264|mjpeg|raw and --size WxH are required\n");
        return 1;
    }
    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGHUP, &sa, nullptr);

    Recoder r(o);
    return r.run();
}
