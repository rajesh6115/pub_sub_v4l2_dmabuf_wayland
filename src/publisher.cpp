// Publisher: captures frames from /dev/video0 via V4L2 (MMAP), exports each
// buffer as a DMA-BUF, and forwards the file descriptor to a single
// subscriber over a Unix domain socket.
//
// Flow per frame:
//   INIT (send all FDs once) -> FRAME_DATA (send index only) -> ACK -> QBUF
//
// The ack handshake is what keeps the producer/consumer synchronised: we
// only re-queue a buffer once the subscriber is done sampling from it.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>
#include <linux/videodev2.h>

#include "socket_utils.hpp"
#include "message_protocol.hpp"
#include "v4l2_utils.hpp"

using dmabuf::InitMessage;
using dmabuf::FrameDataMessage;
using dmabuf::ScopedFd;
using dmabuf::V4l2Capture;

namespace {

std::atomic<bool> g_running{true};

void on_sigint(int) {
    g_running.store(false);
}

} // namespace

int main(int argc, char** argv) {
    // Default capture parameters; override via CLI as needed. Start with YUYV
    // because every USB UVC webcam supports it natively.
    std::string device = "/dev/video0";
    uint32_t width = 640;
    uint32_t height = 480;
    uint32_t v4l2_format = V4L2_PIX_FMT_YUYV;
    std::string socket_path = dmabuf::kDefaultSocketPath;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&](const std::string& flag) {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", flag.c_str());
                std::exit(2);
            }
            return std::string(argv[++i]);
        };
        if (a == "--device")        device = next(a);
        else if (a == "--width")    width = std::stoi(next(a));
        else if (a == "--height")   height = std::stoi(next(a));
        else if (a == "--socket")   socket_path = next(a);
        else if (a == "--nv12")     v4l2_format = V4L2_PIX_FMT_NV12;
        else if (a == "--yuyv")     v4l2_format = V4L2_PIX_FMT_YUYV;
        else {
            std::fprintf(stderr,
                "usage: %s [--device /dev/videoN] [--width W] [--height H]"
                " [--socket PATH] [--yuyv|--nv12]\n", argv[0]);
            return 2;
        }
    }

    std::signal(SIGINT,  on_sigint);
    std::signal(SIGTERM, on_sigint);
    std::signal(SIGPIPE, SIG_IGN);

    V4l2Capture cap;
    if (!cap.open(device, width, height, v4l2_format)) return 1;
    if (!cap.start(4)) return 1;

    uint32_t drm_fourcc = dmabuf::v4l2_to_drm_fourcc(cap.pixel_format());
    if (!drm_fourcc) {
        std::fprintf(stderr, "no DRM FOURCC mapping for V4L2 format 0x%x\n",
                     cap.pixel_format());
        return 1;
    }

    ScopedFd listen_fd(dmabuf::create_listening_socket(socket_path));
    if (!listen_fd) return 1;

    std::printf("publisher: waiting for subscriber on %s\n", socket_path.c_str());
    int client_raw = ::accept4(listen_fd.get(), nullptr, nullptr, SOCK_CLOEXEC);
    if (client_raw < 0) {
        std::perror("accept");
        return 1;
    }
    ScopedFd client(client_raw);
    std::printf("publisher: subscriber connected\n");

    // Build list of all buffer FDs (sent once at connection)
    std::vector<int> all_buffer_fds;
    for (const auto& buf : cap.buffers()) {
        all_buffer_fds.push_back(buf.dmabuf_fd);
    }

    // Send INIT message with all buffer FDs (one-time setup)
    InitMessage init{};
    init.buffer_count = static_cast<uint32_t>(cap.buffers().size());
    init.width = cap.width();
    init.height = cap.height();
    init.format = drm_fourcc;
    init.stride = cap.stride();
    init.size = cap.size_image();

    // std::fprintf(stderr, "publisher: about to send INIT message with %zu FDs\n", all_buffer_fds.size());
    if (dmabuf::send_init_message(client.get(), init, all_buffer_fds) < 0) {
        // std::fprintf(stderr, "publisher: failed to send INIT message\n");
        return 1;
    }
    std::printf("publisher: sent INIT with %u buffer FDs\n", init.buffer_count);
    // std::fprintf(stderr, "publisher: INIT message sent successfully\n");

    auto last_log = std::chrono::steady_clock::now();
    uint32_t frames_since_log = 0;
    uint32_t sequence = 0;

    while (g_running.load()) {
        uint32_t idx = 0;
        if (!cap.dequeue(idx)) break;

        FrameDataMessage frame_data{};
        frame_data.buffer_index = idx;
        frame_data.sequence = sequence++;
        frame_data.bytes_used = cap.buffers()[idx].bytesused;

        // Send combined frame data (index + metadata) - NO FDs needed!
        if (dmabuf::send_frame_data(client.get(), frame_data) < 0) {
            cap.requeue(idx);
            break;
        }

        // Wait for subscriber's ACK
        uint32_t ack_seq = 0;
        // std::fprintf(stderr, "publisher: waiting for ACK...\n");
        if (dmabuf::recv_ack(client.get(), ack_seq) != 0) {
            // std::fprintf(stderr, "publisher: failed to receive ACK\n");
            cap.requeue(idx);
            break;
        }
        // std::fprintf(stderr, "publisher: received ACK for sequence %u\n", ack_seq);

        if (!cap.requeue(idx)) break;

        ++frames_since_log;
        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           now - last_log).count();
        if (elapsed >= 1000) {
            std::printf("publisher: %.1f fps (%u frames)\n",
                        frames_since_log * 1000.0 / elapsed,
                        frame_data.sequence);
            std::fflush(stdout);
            frames_since_log = 0;
            last_log = now;
        }
    }

    std::printf("publisher: shutting down\n");
    ::unlink(socket_path.c_str());
    return 0;
}
