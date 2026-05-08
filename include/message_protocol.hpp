#pragma once

#include <cstdint>
#include <vector>

namespace dmabuf {

// Message types for structured communication
enum class MessageType : uint32_t {
    INIT = 0,           // Initial connection - send all buffer FDs
    FRAME_DATA = 1,     // Send buffer index + frame metadata
    ACK = 2,            // Acknowledgment from subscriber
    ERROR = 3,          // Error message
    CLOSE = 4,          // Graceful shutdown
};

// Magic number for message validation (ASCII "DMA0")
constexpr uint32_t kMessageMagic = 0x444D4130;

// Base message header
struct MessageHeader {
    uint32_t magic;     // Magic number for validation (0x444D4130)
    uint32_t type;      // MessageType enum
    uint32_t length;    // Length of payload after header
};

// Frame metadata sent with each frame
struct FrameMeta {
    uint32_t width;
    uint32_t height;
    uint32_t format;   // DRM FOURCC (e.g. DRM_FORMAT_YUYV)
    uint32_t stride;   // bytes per line for plane 0
    uint32_t size;     // total buffer size in bytes
    uint32_t sequence; // frame counter, useful for FPS / debugging
};

// INIT message - sent once at connection with all buffer FDs
struct InitMessage {
    uint32_t buffer_count;      // Number of buffers (e.g., 4)
    uint32_t width;             // Frame width
    uint32_t height;            // Frame height
    uint32_t format;            // DRM FOURCC
    uint32_t stride;            // Bytes per line
    uint32_t size;              // Buffer size
};

// Combined FRAME_INDEX + FRAME_META message
struct FrameDataMessage {
    uint32_t buffer_index;      // Index of buffer to use
    uint32_t sequence;          // Frame sequence number
    uint32_t bytes_used;        // Bytes actually used in this frame
};

// ACK message - acknowledgment
struct AckMessage {
    uint32_t sequence;          // Sequence number being acknowledged
};

// Error message
struct ErrorMessage {
    uint32_t code;              // Error code
    char message[64];           // Error description
};

// Close message
struct CloseMessage {
    uint32_t reason;            // Close reason
};

constexpr const char* kDefaultSocketPath = "/tmp/dma_buf_socket";

} // namespace dmabuf