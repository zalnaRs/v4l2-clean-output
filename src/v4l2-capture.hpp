#pragma once

#include <cstdint>
#include <string>
#include <vector>

class V4L2Capture {
public:
    enum class ReadResult {
        Frame,
        Timeout,
        Error
    };

    V4L2Capture() = default;
    ~V4L2Capture();
    V4L2Capture(const V4L2Capture &) = delete;
    V4L2Capture &operator=(const V4L2Capture &) = delete;

    bool Open(const std::string &device, std::string &error);
    ReadResult ReadFrame(std::vector<uint8_t> &bgra, std::string &error,
                         int timeout_ms = 1000);
    void Close();

    uint32_t Width() const { return width_; }
    uint32_t Height() const { return height_; }
    uint32_t PixelFormat() const { return pixel_format_; }

private:
    struct Buffer {
        void *address{nullptr};
        size_t length{0};
    };

    bool ConvertFrame(const uint8_t *data, size_t length,
                      std::vector<uint8_t> &bgra, std::string &error) const;

    int fd_{-1};
    uint32_t width_{0};
    uint32_t height_{0};
    uint32_t pixel_format_{0};
    uint32_t bytes_per_line_{0};
    uint32_t colorspace_{0};
    uint32_t quantization_{0};
    std::vector<Buffer> buffers_;
    bool streaming_{false};
};
