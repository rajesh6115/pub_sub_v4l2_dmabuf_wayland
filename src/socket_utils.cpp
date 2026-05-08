#include "socket_utils.hpp"
#include "message_protocol.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

namespace dmabuf {

ScopedFd::~ScopedFd() {
    if (fd_ >= 0) ::close(fd_);
}

ScopedFd& ScopedFd::operator=(ScopedFd&& other) noexcept {
    if (this != &other) {
        if (fd_ >= 0) ::close(fd_);
        fd_ = other.fd_;
        other.fd_ = -1;
    }
    return *this;
}

int ScopedFd::release() {
    int fd = fd_;
    fd_ = -1;
    return fd;
}

void ScopedFd::reset(int fd) {
    if (fd_ >= 0) ::close(fd_);
    fd_ = fd;
}

static bool fill_sockaddr(sockaddr_un& addr, const std::string& path) {
    if (path.size() + 1 > sizeof(addr.sun_path)) {
        std::fprintf(stderr, "socket path too long: %s\n", path.c_str());
        return false;
    }
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size());
    return true;
}

int create_listening_socket(const std::string& path) {
    int s = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) {
        std::perror("socket");
        return -1;
    }

    // Stale socket files from a prior run will make bind() fail with EADDRINUSE.
    ::unlink(path.c_str());

    sockaddr_un addr{};
    if (!fill_sockaddr(addr, path)) {
        ::close(s);
        return -1;
    }

    if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::perror("bind");
        ::close(s);
        return -1;
    }

    if (::listen(s, 1) < 0) {
        std::perror("listen");
        ::close(s);
        return -1;
    }
    return s;
}

int connect_to_socket(const std::string& path) {
    int s = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) {
        std::perror("socket");
        return -1;
    }

    sockaddr_un addr{};
    if (!fill_sockaddr(addr, path)) {
        ::close(s);
        return -1;
    }

    if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::perror("connect");
        ::close(s);
        return -1;
    }
    return s;
}

// ========== Old API (kept for backward compatibility) ==========

int send_frame(int sock_fd, const FrameMeta& meta, int dmabuf_fd) {
    iovec iov{};
    iov.iov_base = const_cast<FrameMeta*>(&meta);
    iov.iov_len = sizeof(meta);

    char cbuf[CMSG_SPACE(sizeof(int))];
    std::memset(cbuf, 0, sizeof(cbuf));

    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(cmsg), &dmabuf_fd, sizeof(int));

    ssize_t n = ::sendmsg(sock_fd, &msg, MSG_NOSIGNAL);
    if (n < 0) {
        std::perror("sendmsg");
        return -1;
    }
    if (static_cast<size_t>(n) != sizeof(meta)) {
        std::fprintf(stderr, "short sendmsg: %zd of %zu\n", n, sizeof(meta));
        return -1;
    }
    return 0;
}

int recv_frame(int sock_fd, FrameMeta& meta, int& dmabuf_fd) {
    dmabuf_fd = -1;

    iovec iov{};
    iov.iov_base = &meta;
    iov.iov_len = sizeof(meta);

    char cbuf[CMSG_SPACE(sizeof(int))];
    std::memset(cbuf, 0, sizeof(cbuf));

    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    ssize_t n = ::recvmsg(sock_fd, &msg, MSG_CMSG_CLOEXEC);
    if (n == 0) return 1;
    if (n < 0) {
        std::perror("recvmsg");
        return -1;
    }
    if (static_cast<size_t>(n) != sizeof(meta)) {
        std::fprintf(stderr, "short recvmsg: %zd of %zu\n", n, sizeof(meta));
        return -1;
    }
    if (msg.msg_flags & MSG_CTRUNC) {
        std::fprintf(stderr, "ancillary data was truncated\n");
        return -1;
    }

    for (cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
            std::memcpy(&dmabuf_fd, CMSG_DATA(cmsg), sizeof(int));
            break;
        }
    }
    if (dmabuf_fd < 0) {
        std::fprintf(stderr, "recvmsg: missing SCM_RIGHTS\n");
        return -1;
    }
    return 0;
}

// ========== New Message Protocol Functions ==========

// Helper: send a message with optional FDs
static int send_message(int sock_fd, MessageType type,
                       const void* payload, size_t payload_len,
                       const int* fds = nullptr, size_t fd_count = 0) {
    if (fd_count > 255) return -1;

    MessageHeader header{};
    header.magic = kMessageMagic;
    header.type = static_cast<uint32_t>(type);
    header.length = payload_len;

    // std::fprintf(stderr, "send_message: type=%d, payload_len=%zu, fd_count=%zu\n",
    //              type, payload_len, fd_count);

    char cbuf[CMSG_SPACE(sizeof(int) * fd_count)];
    std::memset(cbuf, 0, sizeof(cbuf));

    iovec iov[2];
    iov[0].iov_base = &header;
    iov[0].iov_len = sizeof(header);
    iov[1].iov_base = const_cast<void*>(payload);
    iov[1].iov_len = payload_len;

    msghdr msg{};
    msg.msg_iov = iov;
    msg.msg_iovlen = (payload ? 2 : 1);
    msg.msg_control = cbuf;
    msg.msg_controllen = (fd_count > 0) ? sizeof(cbuf) : 0;

    if (fd_count > 0) {
        cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int) * fd_count);
        std::memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * fd_count);
        // std::fprintf(stderr, "send_message: FDs prepared, cmsg_len=%zu\n", cmsg->cmsg_len);
    }

    ssize_t n = ::sendmsg(sock_fd, &msg, MSG_NOSIGNAL);
    if (n < 0) {
        std::perror("sendmsg");
        return -1;
    }

    size_t expected = sizeof(header) + payload_len;
    if (static_cast<size_t>(n) != expected) {
        // std::fprintf(stderr, "send_message: short write %zd of %zu\n", n, expected);
        return -1;
    }
    // std::fprintf(stderr, "send_message: sent %zd bytes\n", n);
    return 0;
}

// Send INIT message with all buffer FDs
int send_init_message(int sock_fd, const InitMessage& init,
                      const std::vector<int>& fds) {
    // std::fprintf(stderr, "send_init_message: sending %zu FDs\n", fds.size());
    // std::fprintf(stderr, "send_init_message: sizeof(InitMessage)=%zu\n", sizeof(init));
    int ret = send_message(sock_fd, MessageType::INIT,
                       &init, sizeof(init),
                       fds.data(), fds.size());
    // std::fprintf(stderr, "send_init_message: result=%d\n", ret);
    return ret;
}

// Send combined frame data (index + metadata) - NO SCM_RIGHTS needed
int send_frame_data(int sock_fd, const FrameDataMessage& data) {
    return send_message(sock_fd, MessageType::FRAME_DATA,
                       &data, sizeof(data));
}

// Send ACK message
int send_ack(int sock_fd, uint32_t sequence) {
    AckMessage msg{};
    msg.sequence = sequence;
    int ret = send_message(sock_fd, MessageType::ACK,
                       &msg, sizeof(msg));
    // std::fprintf(stderr, "send_ack: sent ACK for sequence %u, result=%d\n", sequence, ret);
    return ret;
}

// Send ERROR message
int send_error(int sock_fd, uint32_t code, const char* msg) {
    ErrorMessage emsg{};
    emsg.code = code;
    std::strncpy(emsg.message, msg, sizeof(emsg.message) - 1);
    emsg.message[sizeof(emsg.message) - 1] = '\0';
    return send_message(sock_fd, MessageType::ERROR,
                       &emsg, sizeof(emsg));
}

// Send CLOSE message
int send_close(int sock_fd, uint32_t reason) {
    CloseMessage cmsg{};
    cmsg.reason = reason;
    return send_message(sock_fd, MessageType::CLOSE,
                       &cmsg, sizeof(cmsg));
}

// Helper: receive a message
static int recv_message(int sock_fd, MessageType& type,
                        void* payload, size_t* payload_len,
                        std::vector<int>* fds = nullptr,
                        size_t expected_fd_count = 0) {
    MessageHeader header{};

    // Calculate total expected data size
    size_t total_payload_size = 0;
    if (payload && payload_len) {
        total_payload_size = *payload_len;
    }

    // If we expect FDs, we need to receive header + payload + FDs in one recvmsg
    // Otherwise, we can receive header first, then payload
    bool need_ancillary = (expected_fd_count > 0);

    if (need_ancillary) {
        // Receive everything in one recvmsg call
        char cbuf[CMSG_SPACE(sizeof(int) * 256)];
        std::memset(cbuf, 0, sizeof(cbuf));

        iovec iov[2];
        iov[0].iov_base = &header;
        iov[0].iov_len = sizeof(header);
        iov[1].iov_base = payload;
        iov[1].iov_len = total_payload_size;

        msghdr msg{};
        msg.msg_iov = iov;
        msg.msg_iovlen = (payload ? 2 : 1);
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);

        // std::fprintf(stderr, "recv_message: waiting for header+payload+FDs (expected %zu FDs)...\n", expected_fd_count);
        ssize_t n = ::recvmsg(sock_fd, &msg, MSG_CMSG_CLOEXEC);
        // std::fprintf(stderr, "recv_message: recvmsg returned %zd, msg_controllen=%zu, msg_flags=%d\n",
        //              n, msg.msg_controllen, msg.msg_flags);
        if (n < 0) {
            std::perror("recvmsg");
            return -1;
        }

        // Check if we received enough for header
        if (n < static_cast<ssize_t>(sizeof(header))) {
            // std::fprintf(stderr, "recv_message: short read %zd of %zu\n", n, sizeof(header));
            return -1;
        }

        if (header.magic != kMessageMagic) {
            // std::fprintf(stderr, "recv_message: invalid magic 0x%x\n", header.magic);
            return -1;
        }

        // std::fprintf(stderr, "recv_message: received header, type=%d, length=%d\n",
        //              header.type, header.length);

        type = static_cast<MessageType>(header.type);

        // Receive FDs from ancillary data
        if (fds && msg.msg_controllen > 0) {
            // std::fprintf(stderr, "recv_message: checking for FDs in ancillary data\n");
            for (cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg;
                 cmsg = CMSG_NXTHDR(&msg, cmsg)) {
                if (cmsg->cmsg_level == SOL_SOCKET &&
                    cmsg->cmsg_type == SCM_RIGHTS) {
                    size_t fd_bytes = cmsg->cmsg_len - CMSG_LEN(0);
                    size_t fd_count = fd_bytes / sizeof(int);
                    fds->resize(fd_count);
                    std::memcpy(fds->data(), CMSG_DATA(cmsg), fd_bytes);
                    // std::fprintf(stderr, "recv_message: received %zu FDs\n", fd_count);
                    break;
                }
            }
        }

        return 0;
    } else {
        // No FDs expected - receive header first, then payload
        // Use a single recvmsg call with combined iov for header + payload
        // to avoid message alignment issues
        char cbuf[CMSG_SPACE(sizeof(int) * 256)];
        std::memset(cbuf, 0, sizeof(cbuf));

        iovec iov[2];
        iov[0].iov_base = &header;
        iov[0].iov_len = sizeof(header);
        iov[1].iov_base = payload;
        iov[1].iov_len = (payload && payload_len) ? *payload_len : 0;

        msghdr msg{};
        msg.msg_iov = iov;
        msg.msg_iovlen = (payload && payload_len && *payload_len > 0) ? 2 : 1;
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);

        // std::fprintf(stderr, "recv_message: waiting for header+payload (no FDs)...\n");
        ssize_t n = ::recvmsg(sock_fd, &msg, MSG_CMSG_CLOEXEC);
        // std::fprintf(stderr, "recv_message: recvmsg returned %zd, msg_controllen=%zu, msg_flags=%d\n",
        //              n, msg.msg_controllen, msg.msg_flags);
        // std::fflush(stderr);
        if (n < 0) {
            std::perror("recvmsg");
            return -1;
        }

        // Check if we received enough for header
        if (n < static_cast<ssize_t>(sizeof(header))) {
            // std::fprintf(stderr, "recv_message: short read %zd of %zu\n", n, sizeof(header));
            return -1;
        }

        if (header.magic != kMessageMagic) {
            // std::fprintf(stderr, "recv_message: invalid magic 0x%x\n", header.magic);
            return -1;
        }

        // std::fprintf(stderr, "recv_message: received header, type=%d, length=%d\n",
        //              header.type, header.length);

        type = static_cast<MessageType>(header.type);

        // Verify we received the full message
        size_t expected = sizeof(header) + (payload && payload_len ? *payload_len : 0);
        if (static_cast<size_t>(n) != expected) {
            // std::fprintf(stderr, "recv_message: short read %zd of %zu\n", n, expected);
            return -1;
        }

        return 0;
    }
}

// Receive INIT message and all buffer FDs
int recv_init_message(int sock_fd, InitMessage& init,
                      std::vector<int>& fds) {
    // std::fprintf(stderr, "recv_init_message: waiting for INIT message...\n");
    MessageType type;
    size_t payload_len = sizeof(init);
    // We expect up to 256 FDs (max allowed by protocol)
    if (recv_message(sock_fd, type, &init, &payload_len, &fds, 256) != 0) {
        return -1;
    }
    if (type != MessageType::INIT) {
        // std::fprintf(stderr, "recv_init_message: expected INIT, got %d\n", type);
        return -1;
    }
    // std::fprintf(stderr, "recv_init_message: received INIT with %u buffers, %zu FDs\n",
    //              init.buffer_count, fds.size());
    return 0;
}

// Receive combined frame data
int recv_frame_data(int sock_fd, FrameDataMessage& data) {
    MessageType type;
    size_t payload_len = sizeof(data);
    if (recv_message(sock_fd, type, &data, &payload_len) != 0) {
        return -1;
    }
    if (type != MessageType::FRAME_DATA) return -1;
    return 0;
}

// Receive ACK message
int recv_ack(int sock_fd, uint32_t& sequence) {
    MessageType type;
    AckMessage msg{};
    size_t payload_len = sizeof(msg);
    // std::fprintf(stderr, "recv_ack: waiting for ACK message...\n");
    if (recv_message(sock_fd, type, &msg, &payload_len) != 0) {
        // std::fprintf(stderr, "recv_ack: recv_message failed\n");
        return -1;
    }
    // std::fprintf(stderr, "recv_ack: received type=%d, sequence=%u\n", type, msg.sequence);
    if (type != MessageType::ACK) {
        // std::fprintf(stderr, "recv_ack: expected ACK (%d), got %d\n", (int)MessageType::ACK, type);
        return -1;
    }
    sequence = msg.sequence;
    return 0;
}

// Receive ERROR message
int recv_error(int sock_fd, ErrorMessage& err) {
    MessageType type;
    size_t payload_len = sizeof(err);
    if (recv_message(sock_fd, type, &err, &payload_len) != 0) {
        return -1;
    }
    if (type != MessageType::ERROR) return -1;
    return 0;
}

// Receive CLOSE message
int recv_close(int sock_fd, CloseMessage& close) {
    MessageType type;
    size_t payload_len = sizeof(close);
    if (recv_message(sock_fd, type, &close, &payload_len) != 0) {
        return -1;
    }
    if (type != MessageType::CLOSE) return -1;
    return 0;
}

} // namespace dmabuf
