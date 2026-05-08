// Subscriber: opens a Wayland xdg-toplevel window, sets up an EGL/GLES2
// context on it, then loops:
//   INIT (receive all FDs once) -> FRAME_DATA (receive index only) ->
//   EGLImageKHR(LINUX_DMA_BUF_EXT) -> glEGLImageTargetTexture2DOES ->
//   draw quad -> eglSwapBuffers -> send ack
//
// The ack closes the loop with the publisher so it knows the buffer is
// safe to re-queue.
//
// With EGLImage caching: images are created once per buffer and reused
// across frames, avoiding repeated eglCreateImageKHR calls.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>

#include <wayland-client.h>

#include "egl_utils.hpp"
#include "socket_utils.hpp"
#include "message_protocol.hpp"
#include "wayland_utils.hpp"

using dmabuf::EglContext;
using dmabuf::InitMessage;
using dmabuf::FrameDataMessage;
using dmabuf::QuadRenderer;
using dmabuf::ScopedFd;
using dmabuf::WaylandWindow;

namespace {

std::atomic<bool> g_running{true};

void on_sigint(int) { g_running.store(false); }

} // namespace

int main(int argc, char** argv) {
    std::string socket_path = dmabuf::kDefaultSocketPath;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--socket" && i + 1 < argc) socket_path = argv[++i];
        else {
            std::fprintf(stderr, "usage: %s [--socket PATH]\n", argv[0]);
            return 2;
        }
    }

    std::signal(SIGINT,  on_sigint);
    std::signal(SIGTERM, on_sigint);
    std::signal(SIGPIPE, SIG_IGN);

    ScopedFd sock(dmabuf::connect_to_socket(socket_path));
    if (!sock) {
        std::fprintf(stderr, "subscriber: could not connect to %s\n", socket_path.c_str());
        return 1;
    }

    // Receive INIT message with all buffer FDs (one-time setup)
    // std::fprintf(stderr, "subscriber: waiting for INIT message...\n");
    InitMessage init{};
    std::vector<int> raw_fds;

    if (dmabuf::recv_init_message(sock.get(), init, raw_fds) != 0) {
        // std::fprintf(stderr, "subscriber: failed to receive INIT message\n");
        return 1;
    }
    // std::fprintf(stderr, "subscriber: INIT message received successfully\n");

    std::printf("subscriber: received INIT with %u buffers (%ux%u format=0x%x stride=%u)\n",
                init.buffer_count, init.width, init.height,
                init.format, init.stride);

    // Convert raw FDs to ScopedFd for RAII management
    std::vector<ScopedFd> stored_fds;
    for (int fd : raw_fds) {
        stored_fds.emplace_back(fd);
    }

    // Create window based on init message
    WaylandWindow win;
    if (!win.create(init.width, init.height, "dmabuf subscriber")) return 1;

    EglContext egl;
    if (!egl.init(win.display(), win.egl_window())) return 1;

    QuadRenderer renderer;
    if (!renderer.init(init.format)) return 1;
    renderer.set_viewport(static_cast<int>(init.width),
                          static_cast<int>(init.height));

    auto last_log = std::chrono::steady_clock::now();
    uint32_t frames_since_log = 0;

    auto draw_one = [&](uint32_t buffer_index, uint32_t sequence) -> bool {
        if (buffer_index >= stored_fds.size()) {
            // std::fprintf(stderr, "subscriber: invalid buffer index %u (max %zu)\n",
            //             buffer_index, stored_fds.size());
            return false;
        }

        // Build FrameMeta from stored init data
        dmabuf::FrameMeta meta{};
        meta.width = init.width;
        meta.height = init.height;
        meta.format = init.format;
        meta.stride = init.stride;
        meta.size = init.size;
        meta.sequence = sequence;

        // std::fprintf(stderr, "subscriber: drawing buffer %u, sequence %u\n", buffer_index, sequence);
        // Use cached EGLImage - created once per buffer, reused across frames
        EGLImageKHR img = egl.import_dmabuf_cached(stored_fds[buffer_index].get(), meta);
        if (img == EGL_NO_IMAGE_KHR) {
            // std::fprintf(stderr, "subscriber: failed to import DMA-BUF for buffer %u\n", buffer_index);
            return false;
        }
        // std::fprintf(stderr, "subscriber: imported DMA-BUF (cached=%s), drawing\n",
        //              (img != egl.import_dmabuf(stored_fds[buffer_index].get(), meta)) ? "yes" : "no");

        renderer.draw(img,
                      meta.width, meta.height,
                      reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
                          eglGetProcAddress("glEGLImageTargetTexture2DOES")));
        // std::fprintf(stderr, "subscriber: drew quad, swapping buffers\n");
        // std::fflush(stderr);
        // Dispatch pending Wayland events before swap to avoid blocking
        win.dispatch_pending();
        egl.swap_buffers();
        // std::fprintf(stderr, "subscriber: swap_buffers done\n");
        // std::fflush(stderr);
        // NOTE: Do NOT destroy cached images - they persist for the lifetime of the context
        // egl.destroy_image(img);  // Removed for caching

        // Send ACK with sequence number
        if (dmabuf::send_ack(sock.get(), sequence) != 0) {
            // std::fprintf(stderr, "subscriber: failed to send ACK\n");
            return false;
        }

        return true;
    };

    // Process first frame
    FrameDataMessage first_frame{};
    if (dmabuf::recv_frame_data(sock.get(), first_frame) != 0) {
        // std::fprintf(stderr, "subscriber: failed to receive first frame data\n");
        return 1;
    }

    if (!draw_one(first_frame.buffer_index, first_frame.sequence)) {
        // std::fprintf(stderr, "subscriber: draw_one failed for first frame\n");
        return 1;
    }
    win.dispatch_pending();
    ++frames_since_log;

    while (g_running.load() && !win.should_close()) {
        FrameDataMessage frame_data{};
        if (dmabuf::recv_frame_data(sock.get(), frame_data) != 0) {
            std::printf("subscriber: peer closed\n");
            break;
        }

        if (!draw_one(frame_data.buffer_index, frame_data.sequence)) {
            // std::fprintf(stderr, "subscriber: draw_one failed for frame %u\n", frame_data.sequence);
            break;
        }

        if (!win.dispatch_pending()) {
            // std::fprintf(stderr, "subscriber: win.dispatch_pending() failed\n");
            break;
        }

        ++frames_since_log;
        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           now - last_log).count();
        if (elapsed >= 1000) {
            std::printf("subscriber: %.1f fps\n",
                        frames_since_log * 1000.0 / elapsed);
            std::fflush(stdout);
            frames_since_log = 0;
            last_log = now;
        }
    }

    // Destroy cached EGLImages on shutdown
    egl.destroy_cached_images();

    std::printf("subscriber: shutting down\n");
    return 0;
}
