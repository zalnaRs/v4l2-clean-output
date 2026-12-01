#include "v4l2-capture.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace {
int IoctlRetry(int fd, unsigned long request, void *argument)
{
    int result;
    do {
        result = ioctl(fd, request, argument);
    } while (result == -1 && errno == EINTR);
    return result;
}

uint8_t ClampColor(int value)
{
    return static_cast<uint8_t>(std::clamp(value, 0, 255));
}

void YuvToBgra(uint8_t y_value, uint8_t u_value, uint8_t v_value,
               uint32_t colorspace, uint32_t quantization, uint8_t *pixel)
{
    const int u = static_cast<int>(u_value) - 128;
    const int v = static_cast<int>(v_value) - 128;
    const bool full_range = quantization == V4L2_QUANTIZATION_FULL_RANGE;
    int y = y_value;
    int red;
    int green;
    int blue;

    if (full_range) {
        if (colorspace == V4L2_COLORSPACE_REC709) {
            red = (256 * y + 403 * v + 128) >> 8;
            green = (256 * y - 48 * u - 120 * v + 128) >> 8;
            blue = (256 * y + 475 * u + 128) >> 8;
        } else {
            red = (256 * y + 359 * v + 128) >> 8;
            green = (256 * y - 88 * u - 183 * v + 128) >> 8;
            blue = (256 * y + 454 * u + 128) >> 8;
        }
    } else {
        y = std::max(0, y - 16);
        if (colorspace == V4L2_COLORSPACE_REC709) {
            red = (298 * y + 459 * v + 128) >> 8;
            green = (298 * y - 55 * u - 136 * v + 128) >> 8;
            blue = (298 * y + 541 * u + 128) >> 8;
        } else {
            red = (298 * y + 409 * v + 128) >> 8;
            green = (298 * y - 100 * u - 208 * v + 128) >> 8;
            blue = (298 * y + 516 * u + 128) >> 8;
        }
    }

    pixel[0] = ClampColor(blue);
    pixel[1] = ClampColor(green);
    pixel[2] = ClampColor(red);
    pixel[3] = 255;
}

bool HasBytes(size_t length, size_t offset, size_t needed)
{
    return offset <= length && needed <= length - offset;
}
}

V4L2Capture::~V4L2Capture()
{
    Close();
}

bool V4L2Capture::Open(const std::string &device, std::string &error)
{
    Close();
    fd_ = open(device.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd_ < 0) {
        error = "Cannot open " + device + ": " + std::strerror(errno);
        return false;
    }

    v4l2_capability capability{};
    if (IoctlRetry(fd_, VIDIOC_QUERYCAP, &capability) != 0) {
        error = "VIDIOC_QUERYCAP failed: " + std::string(std::strerror(errno));
        Close();
        return false;
    }
    const uint32_t caps = (capability.capabilities & V4L2_CAP_DEVICE_CAPS)
        ? capability.device_caps : capability.capabilities;
    if (!(caps & V4L2_CAP_VIDEO_CAPTURE) || !(caps & V4L2_CAP_STREAMING)) {
        error = "Device must support single-planar video capture and streaming.";
        Close();
        return false;
    }

    v4l2_format format{};
    format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (IoctlRetry(fd_, VIDIOC_G_FMT, &format) != 0) {
        error = "VIDIOC_G_FMT failed: " + std::string(std::strerror(errno));
        Close();
        return false;
    }
    width_ = format.fmt.pix.width;
    height_ = format.fmt.pix.height;
    pixel_format_ = format.fmt.pix.pixelformat;
    bytes_per_line_ = format.fmt.pix.bytesperline;
    colorspace_ = format.fmt.pix.colorspace;
    quantization_ = format.fmt.pix.quantization;
    if (width_ == 0 || height_ == 0) {
        error = "V4L2 device reported an empty video mode.";
        Close();
        return false;
    }

    v4l2_requestbuffers request{};
    request.count = 4;
    request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    request.memory = V4L2_MEMORY_MMAP;
    if (IoctlRetry(fd_, VIDIOC_REQBUFS, &request) != 0 || request.count < 2) {
        error = "V4L2 device cannot allocate streaming buffers.";
        Close();
        return false;
    }

    buffers_.resize(request.count);
    for (uint32_t index = 0; index < request.count; ++index) {
        v4l2_buffer buffer{};
        buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.index = index;
        if (IoctlRetry(fd_, VIDIOC_QUERYBUF, &buffer) != 0) {
            error = "VIDIOC_QUERYBUF failed: " + std::string(std::strerror(errno));
            Close();
            return false;
        }
        void *address = mmap(nullptr, buffer.length, PROT_READ | PROT_WRITE,
                             MAP_SHARED, fd_, buffer.m.offset);
        if (address == MAP_FAILED) {
            error = "Unable to map V4L2 buffer: " + std::string(std::strerror(errno));
            Close();
            return false;
        }
        buffers_[index] = {address, buffer.length};
        if (IoctlRetry(fd_, VIDIOC_QBUF, &buffer) != 0) {
            error = "VIDIOC_QBUF failed: " + std::string(std::strerror(errno));
            Close();
            return false;
        }
    }

    v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (IoctlRetry(fd_, VIDIOC_STREAMON, &type) != 0) {
        error = "VIDIOC_STREAMON failed: " + std::string(std::strerror(errno));
        Close();
        return false;
    }
    streaming_ = true;
    return true;
}

V4L2Capture::ReadResult V4L2Capture::ReadFrame(std::vector<uint8_t> &bgra,
                                              std::string &error, int timeout_ms)
{
    pollfd descriptor{fd_, POLLIN, 0};
    int ready;
    do {
        ready = poll(&descriptor, 1, timeout_ms);
    } while (ready < 0 && errno == EINTR);
    if (ready == 0)
        return ReadResult::Timeout;
    if (ready < 0 || (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL))) {
        error = "Polling the V4L2 device failed: " + std::string(std::strerror(errno));
        return ReadResult::Error;
    }

    v4l2_buffer buffer{};
    buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buffer.memory = V4L2_MEMORY_MMAP;
    if (IoctlRetry(fd_, VIDIOC_DQBUF, &buffer) != 0) {
        if (errno == EAGAIN)
            return ReadResult::Timeout;
        error = "VIDIOC_DQBUF failed: " + std::string(std::strerror(errno));
        return ReadResult::Error;
    }
    if (buffer.index >= buffers_.size()) {
        error = "V4L2 returned an invalid buffer index.";
        return ReadResult::Error;
    }

    const auto &mapped = buffers_[buffer.index];
    bool converted = ConvertFrame(static_cast<const uint8_t *>(mapped.address),
                                  std::min<size_t>(buffer.bytesused, mapped.length),
                                  bgra, error);
    if (IoctlRetry(fd_, VIDIOC_QBUF, &buffer) != 0) {
        error = "VIDIOC_QBUF failed after capture: " + std::string(std::strerror(errno));
        return ReadResult::Error;
    }
    return converted ? ReadResult::Frame : ReadResult::Error;
}

bool V4L2Capture::ConvertFrame(const uint8_t *data, size_t length,
                               std::vector<uint8_t> &bgra, std::string &error) const
{
    const size_t output_size = static_cast<size_t>(width_) * height_ * 4;
    if (output_size / 4 / width_ != height_) {
        error = "V4L2 frame dimensions overflow addressable memory.";
        return false;
    }
    bgra.resize(output_size);

    if (pixel_format_ == V4L2_PIX_FMT_YUYV || pixel_format_ == V4L2_PIX_FMT_UYVY) {
        const size_t stride = bytes_per_line_ ? bytes_per_line_ : static_cast<size_t>(width_) * 2;
        if (stride < static_cast<size_t>(width_) * 2 ||
            !HasBytes(length, 0, stride * height_)) {
            error = "V4L2 YUV 4:2:2 frame is shorter than its reported dimensions.";
            return false;
        }
        for (uint32_t y = 0; y < height_; ++y) {
            const uint8_t *row = data + static_cast<size_t>(y) * stride;
            for (uint32_t x = 0; x < width_; x += 2) {
                const uint8_t *pair = row + static_cast<size_t>(x / 2) * 4;
                const uint8_t y0 = pixel_format_ == V4L2_PIX_FMT_YUYV ? pair[0] : pair[1];
                const uint8_t u = pixel_format_ == V4L2_PIX_FMT_YUYV ? pair[1] : pair[0];
                const uint8_t y1 = pixel_format_ == V4L2_PIX_FMT_YUYV ? pair[2] : pair[3];
                const uint8_t v = pixel_format_ == V4L2_PIX_FMT_YUYV ? pair[3] : pair[2];
                uint8_t *dst = bgra.data() + (static_cast<size_t>(y) * width_ + x) * 4;
                YuvToBgra(y0, u, v, colorspace_, quantization_, dst);
                if (x + 1 < width_)
                    YuvToBgra(y1, u, v, colorspace_, quantization_, dst + 4);
            }
        }
        return true;
    }

    if (pixel_format_ == V4L2_PIX_FMT_RGB24 || pixel_format_ == V4L2_PIX_FMT_BGR24) {
        const size_t stride = bytes_per_line_ ? bytes_per_line_ : static_cast<size_t>(width_) * 3;
        if (stride < static_cast<size_t>(width_) * 3 ||
            !HasBytes(length, 0, stride * height_)) {
            error = "V4L2 RGB frame is shorter than its reported dimensions.";
            return false;
        }
        for (uint32_t y = 0; y < height_; ++y) {
            const uint8_t *src = data + static_cast<size_t>(y) * stride;
            uint8_t *dst = bgra.data() + static_cast<size_t>(y) * width_ * 4;
            for (uint32_t x = 0; x < width_; ++x) {
                const uint8_t *pixel = src + static_cast<size_t>(x) * 3;
                if (pixel_format_ == V4L2_PIX_FMT_RGB24) {
                    dst[x * 4] = pixel[2];
                    dst[x * 4 + 1] = pixel[1];
                    dst[x * 4 + 2] = pixel[0];
                } else {
                    dst[x * 4] = pixel[0];
                    dst[x * 4 + 1] = pixel[1];
                    dst[x * 4 + 2] = pixel[2];
                }
                dst[x * 4 + 3] = 255;
            }
        }
        return true;
    }

    if (pixel_format_ == V4L2_PIX_FMT_NV12) {
        const size_t stride = bytes_per_line_ ? bytes_per_line_ : width_;
        const size_t y_size = stride * height_;
        const size_t chroma_stride = stride;
        const size_t chroma_size = chroma_stride * ((height_ + 1) / 2);
        if (stride < width_ || !HasBytes(length, 0, y_size + chroma_size)) {
            error = "V4L2 NV12 frame is shorter than its reported dimensions.";
            return false;
        }
        const uint8_t *chroma = data + y_size;
        for (uint32_t y = 0; y < height_; ++y) {
            for (uint32_t x = 0; x < width_; ++x) {
                const size_t chroma_offset = static_cast<size_t>(y / 2) * chroma_stride + (x & ~1u);
                if (chroma_offset + 1 >= chroma_size) {
                    error = "V4L2 NV12 chroma plane has an invalid stride.";
                    return false;
                }
                uint8_t *dst = bgra.data() + (static_cast<size_t>(y) * width_ + x) * 4;
                YuvToBgra(data[static_cast<size_t>(y) * stride + x],
                          chroma[chroma_offset], chroma[chroma_offset + 1],
                          colorspace_, quantization_, dst);
            }
        }
        return true;
    }

    if (pixel_format_ == V4L2_PIX_FMT_YUV420 || pixel_format_ == V4L2_PIX_FMT_YVU420) {
        const size_t stride = bytes_per_line_ ? bytes_per_line_ : width_;
        const size_t y_size = stride * height_;
        const size_t chroma_stride = (stride + 1) / 2;
        const size_t chroma_height = (height_ + 1) / 2;
        const size_t chroma_size = chroma_stride * chroma_height;
        if (stride < width_ || !HasBytes(length, 0, y_size + chroma_size * 2)) {
            error = "V4L2 planar YUV frame is shorter than its reported dimensions.";
            return false;
        }
        const uint8_t *first_chroma = data + y_size;
        const uint8_t *second_chroma = first_chroma + chroma_size;
        const uint8_t *u_plane = pixel_format_ == V4L2_PIX_FMT_YUV420
            ? first_chroma : second_chroma;
        const uint8_t *v_plane = pixel_format_ == V4L2_PIX_FMT_YUV420
            ? second_chroma : first_chroma;
        for (uint32_t y = 0; y < height_; ++y) {
            for (uint32_t x = 0; x < width_; ++x) {
                const size_t chroma_offset = static_cast<size_t>(y / 2) * chroma_stride + x / 2;
                uint8_t *dst = bgra.data() + (static_cast<size_t>(y) * width_ + x) * 4;
                YuvToBgra(data[static_cast<size_t>(y) * stride + x],
                          u_plane[chroma_offset], v_plane[chroma_offset],
                          colorspace_, quantization_, dst);
            }
        }
        return true;
    }

    error = "Unsupported V4L2 pixel format: " +
            std::string(reinterpret_cast<const char *>(&pixel_format_), 4);
    return false;
}

void V4L2Capture::Close()
{
    if (fd_ >= 0 && streaming_) {
        v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        IoctlRetry(fd_, VIDIOC_STREAMOFF, &type);
    }
    streaming_ = false;
    for (auto &buffer : buffers_) {
        if (buffer.address && buffer.address != MAP_FAILED)
            munmap(buffer.address, buffer.length);
    }
    buffers_.clear();
    if (fd_ >= 0)
        close(fd_);
    fd_ = -1;
    width_ = height_ = pixel_format_ = bytes_per_line_ = colorspace_ = quantization_ = 0;
}
