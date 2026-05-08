#pragma once

#include <cstdint>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <vector>

#include "message_protocol.hpp"

namespace dmabuf {

// RAII wrapper for a socket file descriptor.
class ScopedFd {
public:
    ScopedFd() = default;
    explicit ScopedFd(int fd) : fd_(fd) {}
    ~ScopedFd();

    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;

    ScopedFd(ScopedFd&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
    ScopedFd& operator=(ScopedFd&& other) noexcept;

    int get() const { return fd_; }
    int release();
    void reset(int fd = -1);
    explicit operator bool() const { return fd_ >= 0; }

private:
    int fd_ = -1;
};

// Server side: create, bind, and listen on a Unix domain stream socket.
// Removes any stale socket file at path. Returns -1 on failure.
int create_listening_socket(const std::string& path);

// Client side: connect to a Unix domain stream socket.
int connect_to_socket(const std::string& path);

// ========== New Message Protocol Functions ==========

// Send INIT message with all buffer FDs (uses SCM_RIGHTS)
int send_init_message(int sock_fd, const InitMessage& init, 
                     const std::vector<int>& fds);

// Receive INIT message and all buffer FDs
int recv_init_message(int sock_fd, InitMessage& init, 
                     std::vector<int>& fds);

// Send combined frame data (index + metadata) - NO SCM_RIGHTS needed
int send_frame_data(int sock_fd, const FrameDataMessage& data);

// Receive combined frame data
int recv_frame_data(int sock_fd, FrameDataMessage& data);

// Send ACK message
int send_ack(int sock_fd, uint32_t sequence);

// Receive ACK message
int recv_ack(int sock_fd, uint32_t& sequence);

// Send ERROR message
int send_error(int sock_fd, uint32_t code, const char* msg);

// Receive ERROR message
int recv_error(int sock_fd, ErrorMessage& err);

// Send CLOSE message
int send_close(int sock_fd, uint32_t reason);

// Receive CLOSE message
int recv_close(int sock_fd, CloseMessage& close);

} // namespace dmabuf
