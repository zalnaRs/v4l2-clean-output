#include "drm-lease-output.hpp"
#include "v4l2-capture.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <csignal>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {
std::atomic<bool> running{true};

void HandleSignal(int)
{
    running = false;
}

struct Options {
    std::string video;
    std::string connector{"auto"};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t refresh_hz{0};
    bool vsync{true};
    bool list_connectors{false};
};

void PrintUsage(const char *program)
{
    std::cout
        << "Usage: " << program << " --video /dev/video0 [options]\n"
        << "       " << program << " --list-connectors\n\n"
        << "Options:\n"
        << "  --video PATH       V4L2 capture device (single-planar streaming)\n"
        << "  --connector NAME   DRM connector name or ID (default: auto)\n"
        << "  --width PIXELS     Output width (default: connector preferred mode)\n"
        << "  --height PIXELS    Output height (default: connector preferred mode)\n"
        << "  --refresh HZ       Output refresh rate (default: preferred rate)\n"
        << "  --vsync on|off     Wait for page flip/vblank (default: on)\n"
        << "  --no-vsync         Alias for --vsync off\n"
        << "  --list-connectors  List connectors offered for DRM leasing and exit\n"
        << "  --help             Show this help\n";
}

bool ParseUnsigned(std::string_view text, uint32_t &value)
{
    if (text.empty())
        return false;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}

bool ParseOptions(int argc, char **argv, Options &options)
{
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            PrintUsage(argv[0]);
            return false;
        }
        if (arg == "--list-connectors") {
            options.list_connectors = true;
            continue;
        }
        if (arg == "--no-vsync") {
            options.vsync = false;
            continue;
        }
        if (arg == "--video" || arg == "--connector" || arg == "--width" ||
            arg == "--height" || arg == "--refresh" || arg == "--vsync") {
            if (++i >= argc) {
                std::cerr << "Missing value for " << arg << ".\n";
                return false;
            }
            const std::string_view value(argv[i]);
            if (arg == "--video")
                options.video = value;
            else if (arg == "--connector")
                options.connector = value;
            else if (arg == "--width") {
                if (!ParseUnsigned(value, options.width)) {
                    std::cerr << "Invalid output width.\n";
                    return false;
                }
            } else if (arg == "--height") {
                if (!ParseUnsigned(value, options.height)) {
                    std::cerr << "Invalid output height.\n";
                    return false;
                }
            } else if (arg == "--refresh") {
                if (!ParseUnsigned(value, options.refresh_hz)) {
                    std::cerr << "Invalid refresh rate.\n";
                    return false;
                }
            } else if (value == "on") {
                options.vsync = true;
            } else if (value == "off") {
                options.vsync = false;
            } else {
                std::cerr << "--vsync must be on or off.\n";
                return false;
            }
            continue;
        }
        std::cerr << "Unknown option: " << arg << ".\n";
        return false;
    }

    if (!options.list_connectors && options.video.empty()) {
        std::cerr << "--video is required unless --list-connectors is used.\n";
        return false;
    }
    if ((options.width == 0) != (options.height == 0)) {
        std::cerr << "--width and --height must be specified together.\n";
        return false;
    }
    return true;
}

void ResizeFrame(const std::vector<uint8_t> &source, uint32_t source_width,
                 uint32_t source_height, std::vector<uint8_t> &destination,
                 uint32_t destination_width, uint32_t destination_height)
{
    destination.resize(static_cast<size_t>(destination_width) * destination_height * 4);
    for (uint32_t y = 0; y < destination_height; ++y) {
        const double source_y = (static_cast<double>(y) + 0.5) *
                                source_height / destination_height - 0.5;
        const double clamped_y = std::clamp(source_y, 0.0,
                                            static_cast<double>(source_height - 1));
        const uint32_t y0 = static_cast<uint32_t>(clamped_y);
        const uint32_t y1 = std::min(y0 + 1, source_height - 1);
        const double fy = clamped_y - y0;
        for (uint32_t x = 0; x < destination_width; ++x) {
            const double source_x = (static_cast<double>(x) + 0.5) *
                                    source_width / destination_width - 0.5;
            const double clamped_x = std::clamp(source_x, 0.0,
                                                static_cast<double>(source_width - 1));
            const uint32_t x0 = static_cast<uint32_t>(clamped_x);
            const uint32_t x1 = std::min(x0 + 1, source_width - 1);
            const double fx = clamped_x - x0;
            const size_t p00 = (static_cast<size_t>(y0) * source_width + x0) * 4;
            const size_t p10 = (static_cast<size_t>(y0) * source_width + x1) * 4;
            const size_t p01 = (static_cast<size_t>(y1) * source_width + x0) * 4;
            const size_t p11 = (static_cast<size_t>(y1) * source_width + x1) * 4;
            const size_t out = (static_cast<size_t>(y) * destination_width + x) * 4;
            for (size_t channel = 0; channel < 4; ++channel) {
                const double top = source[p00 + channel] * (1.0 - fx) +
                                   source[p10 + channel] * fx;
                const double bottom = source[p01 + channel] * (1.0 - fx) +
                                      source[p11 + channel] * fx;
                destination[out + channel] = static_cast<uint8_t>(
                    top * (1.0 - fy) + bottom * fy + 0.5);
            }
        }
    }
}
}

int main(int argc, char **argv)
{
    Options options;
    if (!ParseOptions(argc, argv, options))
        return argc > 1 && (std::string_view(argv[1]) == "--help" ||
                            std::string_view(argv[1]) == "-h") ? 0 : 2;

    DrmLeaseOutput display;
    std::vector<DisplayConnector> connectors;
    std::string error;
    if (!display.Enumerate(connectors, error)) {
        std::cerr << error << '\n';
        return 1;
    }
    if (options.list_connectors) {
        for (const auto &connector : connectors)
            std::cout << connector.id << '\t' << connector.name << '\n';
        return 0;
    }
    if (connectors.empty()) {
        std::cerr << "The compositor did not offer any DRM lease connectors.\n";
        return 1;
    }

    V4L2Capture capture;
    if (!capture.Open(options.video, error)) {
        std::cerr << error << '\n';
        return 1;
    }
    if (!display.Open(options.connector, options.width, options.height,
                      options.refresh_hz, error)) {
        std::cerr << error << '\n';
        return 1;
    }
    std::cout << "Capturing " << capture.Width() << 'x' << capture.Height()
              << " from " << options.video << " to " << display.Name()
              << " at " << display.Width() << 'x' << display.Height() << '@'
              << display.RefreshHz() << " Hz; vsync "
              << (options.vsync ? "on" : "off") << ". Press Ctrl+C to stop.\n";

    std::signal(SIGINT, HandleSignal);
    std::signal(SIGTERM, HandleSignal);
    std::vector<uint8_t> frame;
    std::vector<uint8_t> output_frame;
    while (running) {
        const auto result = capture.ReadFrame(frame, error);
        if (result == V4L2Capture::ReadResult::Timeout)
            continue;
        if (result == V4L2Capture::ReadResult::Error) {
            std::cerr << error << '\n';
            return 1;
        }
        const std::vector<uint8_t> *present_frame = &frame;
        if (capture.Width() != display.Width() || capture.Height() != display.Height()) {
            ResizeFrame(frame, capture.Width(), capture.Height(), output_frame,
                        display.Width(), display.Height());
            present_frame = &output_frame;
        }
        if (!display.Present(*present_frame, options.vsync, error)) {
            std::cerr << error << '\n';
            return 1;
        }
    }
    return 0;
}
