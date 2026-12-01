#include "raylib.h"
#include <cmath>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
struct LogicalMonitor {
    std::string connector;
    std::string mode;
    std::string primary;
    std::string scale;
    std::string transform;
    std::string x;
    std::string y;
};

struct CaptureLease {
    std::string target_monitor;
    std::string video;
    std::string connector;
    std::string vsync;
};

struct LeaseMonitor {
    std::string connector;
    std::string width;
    std::string height;
    std::string refresh;
};

struct DetectedMonitor {
    std::string connector;
    std::string description;
    std::string mode;
    std::vector<std::string> modes;
};

struct Settings {
    std::string gdctl{"gdctl"};
    std::string capture_path;
    std::string default_vsync{"On"};
    std::vector<LogicalMonitor> monitors;
    std::vector<LeaseMonitor> lease_monitors;
    std::vector<CaptureLease> leases;
    std::vector<DetectedMonitor> detected_monitors;
};

struct CaptureProcess {
    pid_t pid{-1};
    int output_fd{-1};
    size_t lease_index{0};
    std::string partial_output;
    std::string last_output;
    std::string state{"Starting"};
    bool running{true};
};

struct EditableField {
    std::string_view name;
    std::string *value;
    bool toggle{false};
    bool monitor_picker{false};
    bool lease_picker{false};
    bool mode_picker{false};
    const std::vector<std::string> *mode_choices{nullptr};
    const std::string *mode_connector{nullptr};
};

enum class Page { Monitors, Captures, Settings };

volatile std::sig_atomic_t interrupted = 0;

void HandleInterrupt(int)
{
    interrupted = 1;
}

std::string DefaultCapturePath(const char *argv0)
{
    std::error_code error;
    const auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
    if (!error) {
        const auto sibling = executable.parent_path() / "v4l2-clean-output";
        if (std::filesystem::exists(sibling, error) && !error)
            return sibling.string();
    }

    const std::filesystem::path invoked(argv0);
    if (invoked.has_parent_path()) {
        const auto sibling = std::filesystem::absolute(invoked, error).parent_path() /
                             "v4l2-clean-output";
        if (!error && std::filesystem::exists(sibling, error) && !error)
            return sibling.string();
    }
    return "v4l2-clean-output";
}

bool ParsePositiveNumber(const std::string &text, uint32_t &value)
{
    if (text.empty())
        return false;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size() &&
           value > 0;
}

bool ParseSignedNumber(const std::string &text)
{
    int32_t value = 0;
    if (text.empty())
        return false;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}

uint32_t ModeWidth(const std::string &mode)
{
    const auto separator = mode.find('x');
    if (separator == std::string::npos)
        return 0;
    uint32_t width = 0;
    const auto result = std::from_chars(mode.data(), mode.data() + separator, width);
    return result.ec == std::errc{} && result.ptr == mode.data() + separator ? width : 0;
}

std::string ParseMode(std::string_view text)
{
    for (size_t start = 0; start < text.size(); ++start) {
        if (text[start] < '0' || text[start] > '9')
            continue;
        size_t end = start;
        while (end < text.size() && text[end] >= '0' && text[end] <= '9')
            ++end;
        if (end == text.size() || text[end++] != 'x')
            continue;
        const size_t height_start = end;
        while (end < text.size() && text[end] >= '0' && text[end] <= '9')
            ++end;
        if (height_start == end || end == text.size() || text[end++] != '@')
            continue;
        const size_t refresh_start = end;
        while (end < text.size() &&
               ((text[end] >= '0' && text[end] <= '9') || text[end] == '.'))
            ++end;
        if (refresh_start != end)
            return std::string(text.substr(start, end - start));
    }
    return {};
}

std::vector<std::string> ParseModes(std::string_view text)
{
    std::vector<std::string> modes;
    for (size_t start = 0; start < text.size(); ++start) {
        if (text[start] < '0' || text[start] > '9')
            continue;
        const auto mode = ParseMode(text.substr(start));
        if (mode.empty())
            continue;
        if (std::find(modes.begin(), modes.end(), mode) == modes.end())
            modes.push_back(mode);
        start += mode.size() - 1;
    }
    return modes;
}

bool RunAndCapture(const std::vector<std::string> &args, std::string &output,
                   std::string &error)
{
    int pipe_fds[2];
    if (pipe(pipe_fds) == -1) {
        error = "Unable to create monitor query pipe: " + std::string(std::strerror(errno));
        return false;
    }
    const pid_t child = fork();
    if (child == -1) {
        error = "Unable to start monitor query: " + std::string(std::strerror(errno));
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        return false;
    }
    if (child == 0) {
        close(pipe_fds[0]);
        if (dup2(pipe_fds[1], STDOUT_FILENO) == -1 ||
            dup2(pipe_fds[1], STDERR_FILENO) == -1) {
            std::perror("dup2");
            _exit(127);
        }
        close(pipe_fds[1]);
        std::vector<char *> argv;
        argv.reserve(args.size() + 1);
        for (const auto &arg : args)
            argv.push_back(const_cast<char *>(arg.c_str()));
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        std::perror(args.front().c_str());
        _exit(127);
    }

    close(pipe_fds[1]);
    std::array<char, 4096> buffer{};
    while (true) {
        const ssize_t count = read(pipe_fds[0], buffer.data(), buffer.size());
        if (count > 0) {
            output.append(buffer.data(), static_cast<size_t>(count));
            if (output.size() > 1024 * 1024) {
                error = "Monitor query output exceeded 1 MiB.";
                kill(child, SIGTERM);
                break;
            }
        } else if (count == 0) {
            break;
        } else if (errno != EINTR) {
            error = "Unable to read monitor query output: " +
                    std::string(std::strerror(errno));
            break;
        }
    }
    close(pipe_fds[0]);
    int status = 0;
    pid_t waited = 0;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited == -1 && errno == EINTR);
    if (waited == -1) {
        error = "Unable to wait for monitor query: " + std::string(std::strerror(errno));
        return false;
    }
    if (!error.empty())
        return false;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        error = output.empty() ? "gdctl show failed." : output;
        return false;
    }
    return true;
}

struct ParsedLogicalMonitor {
    std::string scale{"1"};
    std::string transform{"normal"};
    std::string primary{"No"};
    std::string x{"0"};
    std::string y{"0"};
    size_t expected_members{0};
    bool reading_members{false};
    std::vector<std::string> members;
};

std::vector<DetectedMonitor> ParseDetectedMonitors(
    const std::string &output, std::vector<LogicalMonitor> &logical_monitors,
    bool &layout_supported)
{
    std::vector<DetectedMonitor> detected;
    std::vector<ParsedLogicalMonitor> parsed_logical;
    bool in_logical_section = false;
    bool waiting_for_mode = false;
    size_t current_monitor = 0;
    size_t current_logical = 0;
    std::istringstream lines(output);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.find("Logical monitors:") != std::string::npos) {
            in_logical_section = true;
            waiting_for_mode = false;
            continue;
        }

        if (!in_logical_section) {
            const auto marker = line.find("Monitor ");
            if (marker != std::string::npos &&
                line.find("Logical monitor") == std::string::npos) {
                const auto name_start = marker + std::string_view("Monitor ").size();
                const auto name_end = line.find_first_of(" (", name_start);
                if (name_end != std::string::npos && name_end > name_start) {
                    const auto connector = line.substr(name_start, name_end - name_start);
                    const auto description_start = line.find('(', name_end);
                    const auto description_end = line.rfind(')');
                    const std::string description =
                        description_start != std::string::npos &&
                                description_end != std::string::npos &&
                                description_end > description_start
                            ? line.substr(description_start + 1,
                                          description_end - description_start - 1)
                            : std::string{};
                    detected.push_back({connector, description, {}, {}});
                    current_monitor = detected.size() - 1;
                    waiting_for_mode = false;
                }
            }
            if (line.find("Current mode") != std::string::npos)
                waiting_for_mode = true;
            else {
                const auto modes = ParseModes(line);
                if (!modes.empty() && current_monitor < detected.size()) {
                    auto &monitor = detected[current_monitor];
                    for (const auto &mode : modes) {
                        if (std::find(monitor.modes.begin(), monitor.modes.end(), mode) ==
                            monitor.modes.end())
                            monitor.modes.push_back(mode);
                    }
                    if (waiting_for_mode)
                        monitor.mode = modes.front();
                }
                if (waiting_for_mode)
                    waiting_for_mode = false;
            }
            continue;
        }

        if (line.find("Logical monitor #") != std::string::npos) {
            parsed_logical.emplace_back();
            current_logical = parsed_logical.size() - 1;
            continue;
        }
        if (parsed_logical.empty())
            continue;
        auto &logical = parsed_logical[current_logical];
        const auto position = line.find("Position: (");
        if (position != std::string::npos) {
            int32_t x = 0;
            int32_t y = 0;
            if (std::sscanf(line.c_str() + position, "Position: (%d, %d)", &x, &y) == 2) {
                logical.x = std::to_string(x);
                logical.y = std::to_string(y);
            }
        }
        const auto scale = line.find("Scale:");
        if (scale != std::string::npos) {
            std::istringstream value(line.substr(scale + 6));
            value >> logical.scale;
        }
        const auto transform = line.find("Transform:");
        if (transform != std::string::npos) {
            std::istringstream value(line.substr(transform + 10));
            value >> logical.transform;
        }
        const auto primary = line.find("Primary:");
        if (primary != std::string::npos) {
            logical.primary = line.find("yes", primary) != std::string::npos ? "Yes" : "No";
        }
        const auto members = line.find("Monitors: (");
        if (members != std::string::npos) {
            const auto start = members + std::string_view("Monitors: (").size();
            const auto end = line.find(')', start);
            if (end != std::string::npos) {
                const auto number = std::string_view(line).substr(start, end - start);
                const auto result = std::from_chars(number.data(),
                                                    number.data() + number.size(),
                                                    logical.expected_members);
                logical.reading_members =
                    result.ec == std::errc{} && result.ptr == number.data() + number.size() &&
                    logical.expected_members > 0;
            }
            continue;
        }
        if (logical.reading_members) {
            for (const auto &monitor : detected) {
                const auto found = line.find(monitor.connector);
                if (found == std::string::npos)
                    continue;
                const size_t after = found + monitor.connector.size();
                if (after < line.size() && line[after] != ' ' && line[after] != '(')
                    continue;
                logical.members.push_back(monitor.connector);
                if (logical.members.size() >= logical.expected_members)
                    logical.reading_members = false;
                break;
            }
        }
    }

    logical_monitors.clear();
    layout_supported = true;
    for (const auto &logical : parsed_logical) {
        if (logical.members.size() != 1) {
            layout_supported = false;
            continue;
        }
        const auto found = std::find_if(
            detected.begin(), detected.end(), [&logical](const DetectedMonitor &monitor) {
                return monitor.connector == logical.members.front();
            });
        if (found == detected.end())
            continue;
        logical_monitors.push_back({found->connector, found->mode, logical.primary,
                                    logical.scale, logical.transform,
                                    logical.x, logical.y});
    }
    if (parsed_logical.empty())
        layout_supported = false;
    return detected;
}

Settings DefaultSettings(const char *argv0)
{
    Settings settings;
    settings.capture_path = DefaultCapturePath(argv0);
    settings.leases.push_back({"", "/dev/video0", "connector:466", "On"});
    return settings;
}

LeaseMonitor DefaultLeaseMonitor(const std::string &connector,
                                 const std::vector<DetectedMonitor> &detected)
{
    LeaseMonitor lease{connector, "1920", "1080", "60"};
    const auto monitor = std::find_if(
        detected.begin(), detected.end(), [&connector](const DetectedMonitor &candidate) {
            return candidate.connector == connector;
        });
    if (monitor == detected.end() || monitor->mode.empty())
        return lease;

    const auto x = monitor->mode.find('x');
    const auto at = monitor->mode.find('@');
    if (x == std::string::npos || at == std::string::npos || at <= x)
        return lease;
    lease.width = monitor->mode.substr(0, x);
    lease.height = monitor->mode.substr(x + 1, at - x - 1);
    double rate = 0;
    const auto rate_text = std::string_view(monitor->mode).substr(at + 1);
    const auto parsed =
        std::from_chars(rate_text.data(), rate_text.data() + rate_text.size(), rate);
    if (parsed.ec == std::errc{} && parsed.ptr == rate_text.data() + rate_text.size() &&
        rate >= 1.0 && rate <= 1000.0)
        lease.refresh = std::to_string(static_cast<uint32_t>(rate + 0.5));
    return lease;
}

bool RefreshMonitors(Settings &settings, bool seed_layout, std::string &status)
{
    std::string output;
    std::string error;
    if (!RunAndCapture({settings.gdctl, "show"}, output, error)) {
        status = "gdctl show failed: " + error;
        return false;
    }

    std::vector<LogicalMonitor> current_layout;
    bool layout_supported = false;
    auto detected = ParseDetectedMonitors(output, current_layout, layout_supported);
    if (detected.empty()) {
        status = "gdctl show returned no physical monitor connectors.";
        return false;
    }
    std::string modes_output;
    std::string modes_error;
    if (RunAndCapture({settings.gdctl, "show", "--modes"}, modes_output, modes_error)) {
        std::vector<LogicalMonitor> ignored_layout;
        bool ignored_support = false;
        const auto mode_monitors =
            ParseDetectedMonitors(modes_output, ignored_layout, ignored_support);
        for (auto &monitor : detected) {
            const auto found = std::find_if(
                mode_monitors.begin(), mode_monitors.end(),
                [&monitor](const DetectedMonitor &candidate) {
                    return candidate.connector == monitor.connector;
                });
            if (found != mode_monitors.end()) {
                for (const auto &mode : found->modes) {
                    if (std::find(monitor.modes.begin(), monitor.modes.end(), mode) ==
                        monitor.modes.end())
                        monitor.modes.push_back(mode);
                }
                if (monitor.mode.empty())
                    monitor.mode = found->mode;
            }
        }
    } else {
        modes_error = "Mode query failed: " + modes_error;
    }
    settings.detected_monitors = std::move(detected);
    if (seed_layout) {
        if (layout_supported)
            settings.monitors = std::move(current_layout);
        else
            settings.monitors.clear();
    }

    status = "Discovered " + std::to_string(settings.detected_monitors.size()) +
             " monitors and queried available modes.";
    if (!modes_error.empty())
        status += " " + modes_error;
    if (seed_layout && !layout_supported)
        status += " Existing mirrored/empty logical groups need manual setup.";
    return true;
}

std::vector<std::string> GdctlArguments(const Settings &settings)
{
    std::vector<std::string> args{settings.gdctl, "set"};
    for (const auto &monitor : settings.monitors) {
        args.emplace_back("--logical-monitor");
        if (monitor.primary == "Yes")
            args.emplace_back("--primary");
        args.emplace_back("--monitor");
        args.push_back(monitor.connector);
        args.emplace_back("--scale");
        args.push_back(monitor.scale);
        args.emplace_back("--transform");
        args.push_back(monitor.transform);
        args.emplace_back("--mode");
        args.push_back(monitor.mode);
        args.emplace_back("--x");
        args.push_back(monitor.x);
        args.emplace_back("--y");
        args.push_back(monitor.y);
    }
    for (const auto &monitor : settings.lease_monitors) {
        args.emplace_back("--for-lease-monitor");
        args.push_back(monitor.connector);
    }
    return args;
}

std::vector<std::string> CaptureArguments(const Settings &settings,
                                          const CaptureLease &lease)
{
    const auto target = std::find_if(
        settings.lease_monitors.begin(), settings.lease_monitors.end(),
        [&lease](const LeaseMonitor &monitor) {
            return monitor.connector == lease.target_monitor;
        });
    if (target == settings.lease_monitors.end())
        return {};
    return {
        settings.capture_path,
        "--video",
        lease.video,
        "--connector",
        lease.connector,
        "--width",
        target->width,
        "--height",
        target->height,
        "--refresh",
        target->refresh,
        "--vsync",
        lease.vsync == "On" ? "on" : "off",
    };
}

bool Validate(const Settings &settings, std::string &error,
              bool validate_captures = true)
{
    if (settings.gdctl.empty() || (validate_captures && settings.capture_path.empty())) {
        error = "Command executable paths cannot be empty.";
        return false;
    }
    size_t primary_count = 0;
    std::vector<std::string> monitor_connectors;
    for (const auto &monitor : settings.monitors) {
        if (monitor.connector.empty() || monitor.mode.empty() || monitor.scale.empty() ||
            !ParseSignedNumber(monitor.x) || !ParseSignedNumber(monitor.y)) {
            error = "Every logical monitor needs a connector, mode, scale, and valid X/Y positions.";
            return false;
        }
        if (std::find(monitor_connectors.begin(), monitor_connectors.end(),
                      monitor.connector) != monitor_connectors.end()) {
            error = "A logical monitor connector is configured more than once.";
            return false;
        }
        monitor_connectors.push_back(monitor.connector);
        if (monitor.primary == "Yes")
            ++primary_count;
    }
    if (primary_count > 1) {
        error = "Only one logical monitor can be marked primary.";
        return false;
    }

    std::vector<std::string> lease_monitors;
    uint32_t number = 0;
    for (const auto &monitor : settings.lease_monitors) {
        if (monitor.connector.empty() ||
            !ParsePositiveNumber(monitor.width, number) ||
            !ParsePositiveNumber(monitor.height, number) ||
            !ParsePositiveNumber(monitor.refresh, number)) {
            error = "Every lease monitor needs a connector and positive output width, "
                    "height, and refresh rate.";
            return false;
        }
        if (std::find(lease_monitors.begin(), lease_monitors.end(), monitor.connector) !=
            lease_monitors.end()) {
            error = "A monitor for lease is listed more than once.";
            return false;
        }
        if (std::find(monitor_connectors.begin(), monitor_connectors.end(),
                      monitor.connector) != monitor_connectors.end()) {
            error = "A monitor cannot be both in the logical layout and available for lease.";
            return false;
        }
        lease_monitors.push_back(monitor.connector);
    }

    if (!validate_captures)
        return true;

    std::vector<std::string> lease_connectors;
    std::vector<std::string> assigned_monitors;
    for (const auto &lease : settings.leases) {
        if (lease.video.empty() || lease.connector.empty() ||
            lease.target_monitor.empty()) {
            error = "Every capture needs a target lease monitor, video input, and DRM connector.";
            return false;
        }
        if (std::find(lease_monitors.begin(), lease_monitors.end(),
                      lease.target_monitor) == lease_monitors.end()) {
            error = "A capture target must be selected from the lease monitors.";
            return false;
        }
        if (std::find(assigned_monitors.begin(), assigned_monitors.end(),
                      lease.target_monitor) != assigned_monitors.end()) {
            error = "A lease monitor can only be assigned to one capture input.";
            return false;
        }
        assigned_monitors.push_back(lease.target_monitor);
        if (std::find(lease_connectors.begin(), lease_connectors.end(), lease.connector) !=
            lease_connectors.end()) {
            error = "A DRM connector is assigned to more than one capture process.";
            return false;
        }
        lease_connectors.push_back(lease.connector);
    }
    return true;
}


// ----------------------------- Raylib UI ---------------------------------
// Simple white / gray / black / blue palette.
constexpr Color BG{255, 255, 255, 255};
constexpr Color PANEL{244, 246, 248, 255};
constexpr Color PANEL2{226, 232, 240, 255};
constexpr Color BORDER{203, 213, 225, 255};
constexpr Color ACCENT{29, 78, 216, 255};
constexpr Color TEXT{15, 23, 42, 255};
constexpr Color MUTED{100, 116, 139, 255};
constexpr Color GOOD{21, 128, 61, 255};
constexpr Color WARN{180, 83, 9, 255};
constexpr Color BAD{185, 28, 28, 255};

Font g_ui_font{};
bool g_has_custom_font{false};
std::string g_loaded_font_name{"Default"};

std::string ToLowerCopy(std::string_view s)
{
    std::string out(s);
    for (char &c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

int ScoreFontCandidate(const std::filesystem::path &path)
{
    const std::string ext = ToLowerCopy(path.extension().string());
    if (ext != ".ttf" && ext != ".otf" && ext != ".ttc")
        return -1;
    const std::string lower = ToLowerCopy(path.string());
    int score = 0;
    if (lower.find("atkinson") != std::string::npos ||
        lower.find("hyperlegible") != std::string::npos)
        score += 1000;
    else if (lower.find("adwaita") != std::string::npos)
        score += 900;
    else if (lower.find("inter") != std::string::npos ||
             lower.find("noto") != std::string::npos ||
             lower.find("liberation") != std::string::npos ||
             lower.find("dejavu") != std::string::npos)
        score += 200;
    else
        return -1;

    if (lower.find("regular") != std::string::npos)
        score += 50;
    if (lower.find("italic") != std::string::npos ||
        lower.find("oblique") != std::string::npos)
        score -= 30;
    if (lower.find("bold") != std::string::npos ||
        lower.find("black") != std::string::npos ||
        lower.find("light") != std::string::npos ||
        lower.find("thin") != std::string::npos)
        score -= 10;
    return score;
}

std::optional<std::filesystem::path> FindModernSansFontPath()
{
    std::optional<std::filesystem::path> best_path;
    int best_score = -1;
    static constexpr std::array<const char *, 2> kRoots{
        "/usr/share/fonts", "/usr/local/share/fonts"
    };
    std::error_code ec;
    for (const char *root : kRoots) {
        if (!std::filesystem::exists(root, ec))
            continue;
        for (std::filesystem::recursive_directory_iterator it(
                 root, std::filesystem::directory_options::skip_permission_denied, ec),
             end;
             it != end; it.increment(ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            if (!it->is_regular_file(ec))
                continue;
            const int score = ScoreFontCandidate(it->path());
            if (score > best_score) {
                best_score = score;
                best_path = it->path();
            }
        }
    }
    return best_path;
}

Font LoadModernSansFont()
{
    const auto candidate = FindModernSansFontPath();
    if (candidate.has_value()) {
        Font loaded = LoadFontEx(candidate->c_str(), 32, nullptr, 0);
        if (loaded.texture.id != 0) {
            SetTextureFilter(loaded.texture, TEXTURE_FILTER_BILINEAR);
            g_has_custom_font = true;
            g_loaded_font_name = candidate->filename().string();
            std::cout << "Loaded UI font: " << candidate->string() << "\n";
            return loaded;
        }
    }
    g_has_custom_font = false;
    g_loaded_font_name = "Default (raylib)";
    std::cout << "No Atkinson Hyperlegible / Adwaita Sans font found; using default font.\n";
    return GetFontDefault();
}

void UnloadModernSansFont()
{
    if (g_has_custom_font && g_ui_font.texture.id != 0) {
        UnloadFont(g_ui_font);
        g_ui_font = {};
        g_has_custom_font = false;
    }
}

float MeasureUiText(const std::string &s, int size)
{
    if (g_has_custom_font && g_ui_font.texture.id != 0) {
        const float font_size = static_cast<float>(size);
        const float spacing = std::max(0.5f, font_size * 0.04f);
        return MeasureTextEx(g_ui_font, s.c_str(), font_size, spacing).x;
    }
    return static_cast<float>(MeasureText(s.c_str(), size));
}

void TextAt(const std::string &s, float x, float y, int size = 18, Color c = TEXT)
{
    if (g_has_custom_font && g_ui_font.texture.id != 0) {
        const float font_size = static_cast<float>(size);
        const float spacing = std::max(0.5f, font_size * 0.04f);
        DrawTextEx(g_ui_font, s.c_str(), {x, y}, font_size, spacing, c);
    } else {
        DrawText(s.c_str(), static_cast<int>(x), static_cast<int>(y), size, c);
    }
}

void Panel(Rectangle r, Color c = PANEL)
{
    DrawRectangleRounded(r, 0.12f, 8, c);
    DrawRectangleRoundedLinesEx(r, 0.12f, 8, 1.0f, BORDER);
}

bool Button(const char *label, Rectangle r, bool active = false, bool focused = false)
{
    const bool hover = CheckCollisionPointRec(GetMousePosition(), r);
    DrawRectangleRounded(r, 0.18f, 8, active ? ACCENT : (hover || focused ? PANEL2 : PANEL));
    DrawRectangleRoundedLinesEx(r, 0.18f, 8, focused ? 2.0f : 1.0f,
                                active || focused ? ACCENT : BORDER);
    const float tw = MeasureUiText(label, 17);
    TextAt(label, r.x + (r.width - tw) / 2.0f, r.y + (r.height - 18) / 2.0f, 17,
           active ? BG : (focused ? ACCENT : TEXT));
    return hover && IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
}

void DrawHeader(Page page, const Settings &settings, const std::string &status,
                bool back_focused = false, bool *back_clicked = nullptr)
{
    const float w = static_cast<float>(GetScreenWidth());
    DrawRectangle(0, 0, GetScreenWidth(), 94, PANEL);
    DrawLine(0, 94, GetScreenWidth(), 94, BORDER);

    const Rectangle back_rect{24.0f, 25.0f, 96.0f, 42.0f};
    const bool clicked = Button("<- BACK", back_rect, false, back_focused);
    if (back_clicked)
        *back_clicked = clicked;

    TextAt("V4L2 Clean Output", 134, 17, 25, TEXT);
    TextAt("Multi-monitor lease manager  |  Font: " + g_loaded_font_name, 135, 52, 14, MUTED);

    const char *tabs[] = {"MONITORS", "CAPTURE INPUTS", "SETTINGS"};
    float x = w - 470;
    for (int i = 0; i < 3; ++i) {
        Rectangle r{x, 25, i == 1 ? 145.0f : 125.0f, 42};
        Button(tabs[i], r, static_cast<int>(page) == i);
        x += r.width + 8;
    }
    if (!status.empty()) {
        const Color c = status.find("failed") != std::string::npos ||
                        status.find("cannot") != std::string::npos ||
                        status.find("Stop") != std::string::npos ? BAD : WARN;
        Panel({20, static_cast<float>(GetScreenHeight()) - 62,
               static_cast<float>(GetScreenWidth()) - 40, 42}, PANEL);
        TextAt(status, 34, static_cast<float>(GetScreenHeight()) - 51, 15, c);
    }
    (void)settings;
}

void DrawMonitors(const Settings &settings, size_t selected, bool allow_selection)
{
    const float w = static_cast<float>(GetScreenWidth());
    const float top = 120;
    const float gap = 18;
    const float col = (w - 60 - gap) / 2;
    Panel({20, top, col, static_cast<float>(GetScreenHeight()) - 220});
    Panel({40 + col, top, col, static_cast<float>(GetScreenHeight()) - 220});
    TextAt("LOGICAL MONITORS", 40, top + 18, 17, ACCENT);
    TextAt("LEASED MONITORS", 60 + col, top + 18, 17, ACCENT);
    float y = top + 55;
    for (size_t i = 0; i < settings.monitors.size(); ++i, y += 58) {
        const auto &m = settings.monitors[i];
        const bool is_sel = allow_selection && selected == i;
        Rectangle r{32, y, col - 24, 48};
        DrawRectangleRounded(r, 0.12f, 8, is_sel ? PANEL2 : BG);
        if (is_sel)
            DrawRectangleRoundedLinesEx(r, 0.12f, 8, 1.5f, ACCENT);
        TextAt(m.connector + (m.primary == "Yes" ? "  * PRIMARY" : ""),
               45, y + 5, 16, is_sel ? ACCENT : TEXT);
        TextAt(m.mode + "   scale " + m.scale + "   " + m.x + "," + m.y,
               45, y + 27, 13, MUTED);
    }
    if (settings.monitors.empty())
        TextAt("No logical monitors configured", 42, y + 4, 14, MUTED);
    y = top + 55;
    for (size_t i = 0; i < settings.lease_monitors.size(); ++i, y += 58) {
        const auto &m = settings.lease_monitors[i];
        const size_t index = settings.monitors.size() + i;
        const bool is_sel = allow_selection && selected == index;
        Rectangle r{52 + col, y, col - 24, 48};
        DrawRectangleRounded(r, 0.12f, 8, is_sel ? PANEL2 : BG);
        if (is_sel)
            DrawRectangleRoundedLinesEx(r, 0.12f, 8, 1.5f, ACCENT);
        TextAt(m.connector, 65 + col, y + 5, 16, is_sel ? ACCENT : TEXT);
        TextAt(m.width + "x" + m.height + "@" + m.refresh + " Hz",
               65 + col, y + 27, 13, MUTED);
    }
    if (settings.lease_monitors.empty())
        TextAt("No leased monitors configured", 62 + col, y + 4, 14, MUTED);
}

void DrawCaptures(const Settings &settings, const std::vector<CaptureProcess> &processes,
                  size_t selected, bool allow_selection)
{
    TextAt("CAPTURE PROCESSES", 30, 124, 17, ACCENT);
    float y = 160;
    for (size_t i = 0; i < settings.leases.size(); ++i, y += 78) {
        const auto &l = settings.leases[i];
        std::string state = "Not started", log;
        for (const auto &p : processes) {
            if (p.lease_index == i) { state = p.state; log = p.last_output; break; }
        }
        auto target = std::find_if(settings.lease_monitors.begin(), settings.lease_monitors.end(),
            [&l](const LeaseMonitor &m) { return m.connector == l.target_monitor; });
        const std::string target_name = target == settings.lease_monitors.end()
            ? "(no monitor assigned)" : target->connector + " " + target->width + "x" +
              target->height + "@" + target->refresh;
        const bool is_sel = allow_selection && selected == i;
        Rectangle r{24, y, static_cast<float>(GetScreenWidth() - 48), 66};
        Panel(r, is_sel ? PANEL2 : PANEL);
        TextAt(std::to_string(i + 1) + ". " + target_name + " <- " + l.video,
               42, y + 9, 17, is_sel ? ACCENT : TEXT);
        TextAt("DRM " + l.connector + "   VSync " + l.vsync + "   " + state +
               (log.empty() ? "" : "   |   " + log), 42, y + 36, 14,
               state == "Running" ? GOOD : MUTED);
    }
    if (settings.leases.empty())
        TextAt("No capture inputs. Press A to add one.", 35, 170, 16, MUTED);
}

void DrawSettings(const Settings &s, size_t selected, bool allow_selection)
{
    const std::array<std::pair<std::string, const std::string *>, 3> fields{{
        {"gdctl executable", &s.gdctl},
        {"v4l2-clean-output executable", &s.capture_path},
        {"Default capture vsync", &s.default_vsync}
    }};
    TextAt("GLOBAL SETTINGS", 30, 124, 17, ACCENT);
    float y = 165;
    for (size_t i = 0; i < fields.size(); ++i, y += 64) {
        const bool is_sel = allow_selection && selected == i;
        Rectangle r{24, y, static_cast<float>(GetScreenWidth() - 48), 52};
        Panel(r, is_sel ? PANEL2 : PANEL);
        TextAt(fields[i].first, 42, y + 7, 15, MUTED);
        TextAt(*fields[i].second, 42, y + 27, 17, is_sel ? ACCENT : TEXT);
    }
}

std::optional<std::string> PromptText(std::string_view prompt)
{
    std::string value;
    bool done = false;
    bool back_focused = false;
    while (!done && !WindowShouldClose()) {
        bool back_clicked = false;
        const float cx = GetScreenWidth() / 2.0f;
        const float cy = GetScreenHeight() / 2.0f;
        const Rectangle back_rect{cx + 190.0f, cy - 82.0f, 96.0f, 34.0f};

        BeginDrawing();
        ClearBackground(BG);
        Panel({cx - 310, cy - 105, 620, 210});
        TextAt(std::string(prompt), cx - 280, cy - 72, 18, ACCENT);
        back_clicked = Button("<- BACK", back_rect, false, back_focused);
        DrawRectangleLinesEx({cx - 280, cy - 25, 560, 46}, 2, ACCENT);
        TextAt(value + (static_cast<int>(GetTime() * 2) % 2 ? "_" : ""),
               cx - 268, cy - 13, 19, TEXT);
        TextAt("Enter: accept     Up/Down: Back button     Esc: cancel     Backspace: delete",
               cx - 280, cy + 48, 13, MUTED);
        EndDrawing();

        if (back_clicked || IsKeyPressed(KEY_ESCAPE)) return std::nullopt;
        if (IsKeyPressed(KEY_UP) || IsKeyPressed(KEY_DOWN) ||
            IsKeyPressed(KEY_LEFT) || IsKeyPressed(KEY_RIGHT))
            back_focused = !back_focused;
        if (IsKeyPressed(KEY_ENTER)) {
            if (back_focused) return std::nullopt;
            done = true;
        }
        if (!back_focused && IsKeyPressed(KEY_BACKSPACE) && !value.empty())
            value.pop_back();
        int ch;
        while ((ch = GetCharPressed()) > 0) {
            if (ch >= 32 && ch <= 126 && value.size() < 500)
                value.push_back(static_cast<char>(ch));
        }
    }
    if (value.empty()) return std::nullopt;
    return value;
}

template <typename T, typename Label>
std::optional<size_t> ChooseItem(const std::vector<T> &items, Label label,
                                 std::string_view title)
{
    if (items.empty()) return std::nullopt;
    size_t selected = 0;
    bool back_focused = false;
    while (!WindowShouldClose()) {
        bool back_clicked = false;
        const float cx = GetScreenWidth() / 2.0f;
        const float h = static_cast<float>(GetScreenHeight());
        const Rectangle back_rect{cx + 234.0f, 72.0f, 96.0f, 36.0f};

        BeginDrawing();
        ClearBackground(BG);
        Panel({cx - 360, 55, 720, h - 110});
        TextAt(std::string(title), cx - 330, 78, 21, ACCENT);
        back_clicked = Button("<- BACK", back_rect, false, back_focused);

        float y = 124;
        const float maxY = h - 100;
        for (size_t i = 0; i < items.size() && y < maxY; ++i, y += 48) {
            const bool is_sel = !back_focused && (i == selected);
            Rectangle r{cx - 330, y, 660, 40};
            DrawRectangleRounded(r, 0.12f, 8, is_sel ? PANEL2 : BG);
            if (is_sel)
                DrawRectangleRoundedLinesEx(r, 0.12f, 8, 1.5f, ACCENT);
            TextAt(label(items[i]), r.x + 14, r.y + 10, 16,
                   is_sel ? ACCENT : TEXT);
        }
        TextAt("Up/Down/Left/Right: navigate & Back    Enter: choose    Esc / Backspace: back",
               cx - 330, h - 78, 14, MUTED);
        EndDrawing();

        if (back_clicked || IsKeyPressed(KEY_ESCAPE) || IsKeyPressed(KEY_BACKSPACE))
            return std::nullopt;
        if (IsKeyPressed(KEY_LEFT) || IsKeyPressed(KEY_RIGHT))
            back_focused = !back_focused;
        if (IsKeyPressed(KEY_DOWN)) {
            if (back_focused) { back_focused = false; selected = 0; }
            else if (selected + 1 < items.size()) ++selected;
            else back_focused = true;
        }
        if (IsKeyPressed(KEY_UP)) {
            if (back_focused) { back_focused = false; selected = items.size() - 1; }
            else if (selected > 0) --selected;
            else back_focused = true;
        }
        if (IsKeyPressed(KEY_ENTER)) {
            if (back_focused) return std::nullopt;
            return selected;
        }
    }
    return std::nullopt;
}

std::optional<std::string> ChooseMonitor(
    const std::vector<DetectedMonitor> &detected, const std::set<std::string> &excluded,
    std::string_view title)
{
    std::vector<const DetectedMonitor *> choices;
    for (const auto &m : detected) if (!excluded.contains(m.connector)) choices.push_back(&m);
    if (choices.empty()) {
        if (!detected.empty()) return std::nullopt;
        return PromptText(std::string(title) + " (connector): ");
    }
    auto index = ChooseItem(choices, [](const DetectedMonitor *m) {
        return m->connector + "  " + m->mode + "  " + m->description;
    }, title);
    return index ? std::optional<std::string>(choices[*index]->connector) : std::nullopt;
}

std::optional<std::string> ChooseLeaseTarget(
    const std::vector<LeaseMonitor> &monitors, const std::set<std::string> &excluded,
    std::string_view title)
{
    std::vector<const LeaseMonitor *> choices;
    for (const auto &m : monitors) if (!excluded.contains(m.connector)) choices.push_back(&m);
    auto index = ChooseItem(choices, [](const LeaseMonitor *m) {
        return m->connector + "  " + m->width + "x" + m->height + "@" + m->refresh;
    }, title);
    return index ? std::optional<std::string>(choices[*index]->connector) : std::nullopt;
}

std::optional<std::string> ChooseMode(
    const std::vector<std::string> &modes, std::string_view current,
    std::string_view connector)
{
    std::vector<std::string> choices = modes;
    if (std::find(choices.begin(), choices.end(), current) == choices.end())
        choices.emplace_back(current);
    choices.emplace_back("Custom mode...");
    auto index = ChooseItem(choices, [current](const std::string &m) {
        return m + (m == current ? "  (current)" : "");
    }, "Display modes: " + std::string(connector));
    if (!index) return std::nullopt;
    if (choices[*index] == "Custom mode...")
        return PromptText("Custom mode (WIDTHxHEIGHT@HZ): ");
    return choices[*index];
}

void EditField(EditableField field, const std::vector<DetectedMonitor> &detected,
               const std::vector<LeaseMonitor> &lease_monitors,
               const std::set<std::string> &excluded, std::string &status)
{
    if (field.mode_picker) {
        auto m = std::find_if(detected.begin(), detected.end(), [&field](const auto &v) {
            return v.connector == *field.mode_connector;
        });
        const auto &modes = m == detected.end() ? *field.mode_choices : m->modes;
        auto v = ChooseMode(modes, *field.value, *field.mode_connector);
        if (v) { *field.value = *v; status.clear(); }
    } else if (field.lease_picker) {
        auto v = ChooseLeaseTarget(lease_monitors, excluded, field.name);
        if (v) { *field.value = *v; status.clear(); }
    } else if (field.monitor_picker) {
        auto v = ChooseMonitor(detected, excluded, field.name);
        if (v) { *field.value = *v; status.clear(); }
    } else if (field.toggle) {
        if (*field.value == "Yes") *field.value = "No";
        else if (*field.value == "No") *field.value = "Yes";
        else if (*field.value == "On") *field.value = "Off";
        else *field.value = "On";
        status.clear();
    } else {
        auto v = PromptText(std::string(field.name) + " [" + *field.value + "]");
        if (v) { *field.value = *v; status.clear(); }
    }
}

void EditRecord(const std::string &title, std::vector<EditableField> fields,
                const std::vector<DetectedMonitor> &detected,
                const std::vector<LeaseMonitor> &lease_monitors,
                const std::set<std::string> &excluded, std::string &status)
{
    size_t selected = 0;
    bool back_focused = false;
    while (!WindowShouldClose()) {
        bool back_clicked = false;
        const float cx = GetScreenWidth() / 2.0f;
        const float h = static_cast<float>(GetScreenHeight());
        const Rectangle back_rect{cx + 254.0f, 56.0f, 96.0f, 36.0f};

        BeginDrawing();
        ClearBackground(BG);
        Panel({cx - 380, 40, 760, h - 80});
        TextAt(title, cx - 350, 62, 22, ACCENT);
        back_clicked = Button("<- BACK", back_rect, false, back_focused);

        float y = 112;
        for (size_t i = 0; i < fields.size(); ++i, y += 56) {
            const bool is_sel = !back_focused && (i == selected);
            Rectangle r{cx - 350, y, 700, 48};
            DrawRectangleRounded(r, 0.12f, 8, is_sel ? PANEL2 : BG);
            if (is_sel)
                DrawRectangleRoundedLinesEx(r, 0.12f, 8, 1.5f, ACCENT);
            TextAt(std::string(fields[i].name), r.x + 14, r.y + 5, 14, MUTED);
            TextAt(*fields[i].value, r.x + 14, r.y + 24, 16,
                   is_sel ? ACCENT : TEXT);
        }
        TextAt("Up/Down/Left/Right: navigate & Back    Enter: edit    Space: toggle    Esc / Backspace: back",
               cx - 350, h - 68, 14, MUTED);
        EndDrawing();

        if (back_clicked || IsKeyPressed(KEY_ESCAPE) || IsKeyPressed(KEY_BACKSPACE)) break;
        if (IsKeyPressed(KEY_LEFT) || IsKeyPressed(KEY_RIGHT))
            back_focused = !back_focused;
        if (IsKeyPressed(KEY_DOWN)) {
            if (back_focused) { back_focused = false; selected = 0; }
            else if (selected + 1 < fields.size()) ++selected;
            else back_focused = true;
        }
        if (IsKeyPressed(KEY_UP)) {
            if (back_focused) { back_focused = false; selected = fields.size() - 1; }
            else if (selected > 0) --selected;
            else back_focused = true;
        }
        if (IsKeyPressed(KEY_ENTER) || IsKeyPressed(KEY_SPACE)) {
            if (back_focused) break;
            EditField(fields[selected], detected, lease_monitors, excluded, status);
        }
    }
}

std::vector<EditableField> MonitorFields(LogicalMonitor &m,
                                         const std::vector<DetectedMonitor> &detected)
{
    static const std::vector<std::string> no_modes;
    auto found = std::find_if(detected.begin(), detected.end(), [&m](const auto &v) {
        return v.connector == m.connector;
    });
    const auto *modes = found == detected.end() ? &no_modes : &found->modes;
    return {
        {"Monitor connector", &m.connector, false, true},
        {"Mode", &m.mode, false, false, false, true, modes, &m.connector},
        {"Primary (Yes/No)", &m.primary, true},
        {"Scale", &m.scale}, {"Transform", &m.transform},
        {"X position", &m.x}, {"Y position", &m.y}
    };
}
std::vector<EditableField> LeaseFields(CaptureLease &l)
{
    return {{"Lease monitor output", &l.target_monitor, false, false, true},
            {"V4L2 video device", &l.video},
            {"DRM connector ID/name", &l.connector},
            {"Vsync (On/Off)", &l.vsync, true}};
}
std::vector<EditableField> LeaseMonitorFields(LeaseMonitor &m)
{
    return {{"Monitor connector", &m.connector, false, true},
            {"Output width", &m.width}, {"Output height", &m.height},
            {"Output refresh (Hz)", &m.refresh}};
}
std::vector<EditableField> SettingsFields(Settings &s)
{
    return {{"gdctl executable", &s.gdctl},
            {"v4l2-clean-output executable", &s.capture_path},
            {"Default capture vsync (On/Off)", &s.default_vsync, true}};
}

void Draw(Page page, const Settings &settings, const std::vector<CaptureProcess> &processes,
          size_t selected, const std::string &status, bool back_focused, bool *back_clicked)
{
    ClearBackground(BG);
    DrawHeader(page, settings, status, back_focused, back_clicked);
    if (page == Page::Monitors) DrawMonitors(settings, selected, !back_focused);
    else if (page == Page::Captures) DrawCaptures(settings, processes, selected, !back_focused);
    else DrawSettings(settings, selected, !back_focused);
    DrawRectangle(0, GetScreenHeight()-36, GetScreenWidth(), 36, PANEL);
    DrawLine(0, GetScreenHeight()-36, GetScreenWidth(), GetScreenHeight()-36, BORDER);
    TextAt("Up/Down: navigate   Left/Right: tab & Back   Esc / Backspace: back   Enter: select   Q: quit",
           24, static_cast<float>(GetScreenHeight()) - 27, 14, MUTED);
}
std::string DefaultVideoDevice(const Settings &settings)
{
    for (unsigned int suffix = 0; suffix < 1000; ++suffix) {
        const auto name = "/dev/video" + std::to_string(suffix);
        if (std::none_of(settings.leases.begin(), settings.leases.end(),
                         [&name](const CaptureLease &lease) {
                             return lease.video == name;
                         }))
            return name;
    }
    return "/dev/video-new";
}

std::string DefaultDrmConnector(const Settings &settings)
{
    for (unsigned int suffix = 466; suffix < 100000; ++suffix) {
        const auto name = "connector:" + std::to_string(suffix);
        if (std::none_of(settings.leases.begin(), settings.leases.end(),
                         [&name](const CaptureLease &lease) {
                             return lease.connector == name;
                         }))
            return name;
    }
    return "connector:new";
}

void AddMonitor(Settings &settings, std::string &status)
{
    std::set<std::string> excluded;
    for (const auto &monitor : settings.lease_monitors)
        excluded.insert(monitor.connector);
    for (const auto &monitor : settings.monitors)
        excluded.insert(monitor.connector);
    const auto connector =
        ChooseMonitor(settings.detected_monitors, excluded, "Add logical monitor");
    if (!connector) {
        status = "No unassigned detected monitor selected.";
        return;
    }
    int32_t next_x = 0;
    for (const auto &monitor : settings.monitors) {
        int32_t x = 0;
        if (ParseSignedNumber(monitor.x)) {
            const auto result = std::from_chars(monitor.x.data(),
                                                 monitor.x.data() + monitor.x.size(), x);
            if (result.ec == std::errc{})
                next_x = std::max(next_x, x + static_cast<int32_t>(ModeWidth(monitor.mode)));
        }
    }
    const auto detected = std::find_if(
        settings.detected_monitors.begin(), settings.detected_monitors.end(),
        [&connector](const DetectedMonitor &monitor) {
            return monitor.connector == *connector;
        });
    settings.monitors.push_back({*connector,
                                 detected == settings.detected_monitors.end() ||
                                         detected->mode.empty()
                                     ? "1920x1080@60"
                                     : detected->mode,
                                 settings.monitors.empty() ? "Yes" : "No",
                                 "1", "normal",
                                 std::to_string(next_x), "0"});
    status.clear();
}

void AddLeaseMonitor(Settings &settings, std::string &status)
{
    std::set<std::string> excluded;
    for (const auto &monitor : settings.lease_monitors)
        excluded.insert(monitor.connector);
    for (const auto &monitor : settings.monitors)
        excluded.insert(monitor.connector);
    const auto connector =
        ChooseMonitor(settings.detected_monitors, excluded, "Add monitor for lease");
    if (!connector) {
        status = "No unassigned detected monitor selected.";
        return;
    }
    settings.lease_monitors.push_back(DefaultLeaseMonitor(*connector,
                                                          settings.detected_monitors));
    const auto unassigned = std::find_if(
        settings.leases.begin(), settings.leases.end(),
        [](const CaptureLease &lease) { return lease.target_monitor.empty(); });
    if (unassigned != settings.leases.end())
        unassigned->target_monitor = *connector;
    status.clear();
}

void AddCapture(Settings &settings)
{
    std::string target;
    for (const auto &monitor : settings.lease_monitors) {
        const bool assigned = std::any_of(
            settings.leases.begin(), settings.leases.end(),
            [&monitor](const CaptureLease &lease) {
                return lease.target_monitor == monitor.connector;
            });
        if (!assigned) {
            target = monitor.connector;
            break;
        }
    }
    settings.leases.push_back({target,
                               DefaultVideoDevice(settings),
                               DefaultDrmConnector(settings),
                               settings.default_vsync});
}


int RunCommand(const std::vector<std::string> &args)
{
    std::cout << "\nRunning:";
    for (const auto &arg : args) std::cout << ' ' << std::quoted(arg);
    std::cout << "\n";
    std::vector<char *> argv;
    for (const auto &arg : args) argv.push_back(const_cast<char *>(arg.c_str()));
    argv.push_back(nullptr);
    const pid_t child = fork();
    if (child == -1) return -1;
    if (child == 0) {
        execvp(argv[0], argv.data());
        std::perror(args.front().c_str());
        _exit(127);
    }
    int status = 0;
    while (waitpid(child, &status, 0) == -1) {
        if (errno == EINTR) continue;
        return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}
bool AnyRunning(const std::vector<CaptureProcess> &processes)
{
    return std::any_of(processes.begin(), processes.end(),
                       [](const CaptureProcess &process) { return process.running; });
}

void ClearProcesses(std::vector<CaptureProcess> &processes)
{
    for (auto &process : processes) {
        if (process.output_fd >= 0)
            close(process.output_fd);
    }
    processes.clear();
}

void SetProcessState(CaptureProcess &process, int status)
{
    process.running = false;
    if (WIFEXITED(status))
        process.state = "Exit " + std::to_string(WEXITSTATUS(status));
    else if (WIFSIGNALED(status))
        process.state = "Signal " + std::to_string(WTERMSIG(status));
    else
        process.state = "Stopped";
}

void DrainOutput(CaptureProcess &process)
{
    if (process.output_fd < 0)
        return;
    std::array<char, 4096> buffer{};
    while (true) {
        const ssize_t count = read(process.output_fd, buffer.data(), buffer.size());
        if (count > 0) {
            process.partial_output.append(buffer.data(), static_cast<size_t>(count));
            size_t newline = 0;
            while ((newline = process.partial_output.find('\n')) != std::string::npos) {
                process.last_output = process.partial_output.substr(0, newline);
                process.partial_output.erase(0, newline + 1);
            }
            if (process.partial_output.size() > 1024) {
                process.last_output = process.partial_output.substr(
                    process.partial_output.size() - 1024);
                process.partial_output.clear();
            }
            continue;
        }
        if (count == 0) {
            if (!process.partial_output.empty())
                process.last_output = process.partial_output;
            close(process.output_fd);
            process.output_fd = -1;
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            close(process.output_fd);
            process.output_fd = -1;
        }
        break;
    }
}

void UpdateProcesses(std::vector<CaptureProcess> &processes)
{
    for (auto &process : processes) {
        DrainOutput(process);
        if (!process.running)
            continue;
        int status = 0;
        const pid_t result = waitpid(process.pid, &status, WNOHANG);
        if (result == process.pid)
            SetProcessState(process, status);
        else if (result == -1 && errno != EINTR) {
            process.running = false;
            process.state = "Wait error";
        }
    }
}

bool StartCaptures(const Settings &settings, std::vector<CaptureProcess> &processes,
                   std::string &error)
{
    ClearProcesses(processes);
    for (size_t i = 0; i < settings.leases.size(); ++i) {
        const auto args = CaptureArguments(settings, settings.leases[i]);
        std::vector<char *> argv;
        argv.reserve(args.size() + 1);
        for (const auto &arg : args)
            argv.push_back(const_cast<char *>(arg.c_str()));
        argv.push_back(nullptr);

        int output_pipe[2];
        if (pipe(output_pipe) == -1) {
            error = "Unable to create capture output pipe: " +
                    std::string(std::strerror(errno));
            return false;
        }
        const int flags = fcntl(output_pipe[0], F_GETFL, 0);
        const int read_fd_flags = fcntl(output_pipe[0], F_GETFD, 0);
        const int write_fd_flags = fcntl(output_pipe[1], F_GETFD, 0);
        if (flags == -1 || fcntl(output_pipe[0], F_SETFL, flags | O_NONBLOCK) == -1 ||
            read_fd_flags == -1 ||
            fcntl(output_pipe[0], F_SETFD, read_fd_flags | FD_CLOEXEC) == -1 ||
            write_fd_flags == -1 ||
            fcntl(output_pipe[1], F_SETFD, write_fd_flags | FD_CLOEXEC) == -1) {
            error = "Unable to configure capture output pipe: " +
                    std::string(std::strerror(errno));
            close(output_pipe[0]);
            close(output_pipe[1]);
            return false;
        }

        const pid_t child = fork();
        if (child == -1) {
            error = "Unable to start capture process: " + std::string(std::strerror(errno));
            close(output_pipe[0]);
            close(output_pipe[1]);
            return false;
        }
        if (child == 0) {
            close(output_pipe[0]);
            if (dup2(output_pipe[1], STDOUT_FILENO) == -1 ||
                dup2(output_pipe[1], STDERR_FILENO) == -1) {
                std::perror("dup2");
                _exit(127);
            }
            close(output_pipe[1]);
            execvp(argv[0], argv.data());
            std::perror(args.front().c_str());
            _exit(127);
        }

        close(output_pipe[1]);
        processes.push_back({child, output_pipe[0], i, {}, {}, "Running", true});
    }
    return true;
}

void StopCaptures(std::vector<CaptureProcess> &processes)
{
    for (auto &process : processes) {
        if (process.running)
            kill(process.pid, SIGINT);
    }

    for (int attempt = 0; attempt < 30 && AnyRunning(processes); ++attempt) {
        UpdateProcesses(processes);
        usleep(100000);
    }
    for (auto &process : processes) {
        if (process.running)
            kill(process.pid, SIGTERM);
    }
    for (auto &process : processes) {
        if (!process.running)
            continue;
        int status = 0;
        pid_t result = 0;
        do {
            result = waitpid(process.pid, &status, 0);
        } while (result == -1 && errno == EINTR);
        if (result == process.pid)
            SetProcessState(process, status);
        else {
            process.running = false;
            process.state = "Wait error";
        }
    }
    UpdateProcesses(processes);
}
}

int main(int, char **argv)
{
    std::signal(SIGINT, HandleInterrupt);
    Settings settings = DefaultSettings(argv[0]);
    std::vector<CaptureProcess> processes;
    Page page = Page::Monitors;
    size_t selected = 0;
    bool back_focused = false;
    std::string status;
    RefreshMonitors(settings, true, status);

    SetConfigFlags(FLAG_WINDOW_RESIZABLE | FLAG_VSYNC_HINT);
    InitWindow(1180, 760, "V4L2 Clean Output - raylib");
    SetExitKey(KEY_NULL);
    g_ui_font = LoadModernSansFont();
    SetTargetFPS(60);
    bool done = false;

    auto go_previous_page = [&page, &selected]() {
        int p = static_cast<int>(page);
        p = (p + 2) % 3;
        page = static_cast<Page>(p);
        selected = 0;
    };

    while (!done && !WindowShouldClose()) {
        UpdateProcesses(processes);
        const size_t logical_count = settings.monitors.size();
        const size_t monitor_count = logical_count + settings.lease_monitors.size();
        const size_t count = page == Page::Monitors ? monitor_count :
                             page == Page::Captures ? settings.leases.size() : 3;
        if (count == 0) selected = 0;
        else if (selected >= count) selected = count - 1;

        bool back_clicked = false;
        BeginDrawing();
        Draw(page, settings, processes, selected, status, back_focused, &back_clicked);
        // Clickable tab strip and list rows.
        const float tabX = GetScreenWidth() - 470;
        if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) {
            Vector2 mp = GetMousePosition();
            if (back_clicked) {
                go_previous_page();
            } else if (mp.y >= 20 && mp.y <= 70) {
                back_focused = false;
                if (mp.x >= tabX && mp.x < tabX + 125) page = Page::Monitors;
                else if (mp.x >= tabX + 133 && mp.x < tabX + 278) page = Page::Captures;
                else if (mp.x >= tabX + 286 && mp.x < tabX + 411) page = Page::Settings;
                selected = 0;
            } else if (page == Page::Monitors && mp.y >= 175) {
                back_focused = false;
                const float col = (GetScreenWidth() - 78) / 2.0f;
                size_t row = static_cast<size_t>(std::max(0.0f, (mp.y - 175) / 58));
                if (mp.x < 30 + col) selected = std::min(row, settings.monitors.empty() ? size_t{0} : settings.monitors.size()-1);
                else selected = settings.monitors.size() + std::min(row, settings.lease_monitors.empty() ? size_t{0} : settings.lease_monitors.size()-1);
            } else if (page == Page::Captures && mp.y >= 160) {
                back_focused = false;
                selected = std::min(static_cast<size_t>((mp.y - 160) / 78),
                                    settings.leases.empty() ? size_t{0} : settings.leases.size()-1);
            }
        }
        EndDrawing();

        if (interrupted) {
            interrupted = 0;
            if (AnyRunning(processes)) StopCaptures(processes);
            else done = true;
        }
        if (IsKeyPressed(KEY_UP)) {
            if (back_focused) { back_focused = false; if (count) selected = count - 1; }
            else if (count && selected > 0) --selected;
            else back_focused = true;
        }
        if (IsKeyPressed(KEY_DOWN)) {
            if (back_focused) { back_focused = false; selected = 0; }
            else if (count && selected + 1 < count) ++selected;
            else back_focused = true;
        }
        if (IsKeyPressed(KEY_LEFT) || IsKeyPressed(KEY_RIGHT) || IsKeyPressed(KEY_TAB)) {
            int p = static_cast<int>(page);
            p = (p + ((IsKeyPressed(KEY_LEFT)) ? 2 : 1)) % 3;
            page = static_cast<Page>(p);
            selected = 0;
            back_focused = false;
        }
        if (IsKeyPressed(KEY_ESCAPE) || IsKeyPressed(KEY_BACKSPACE)) {
            go_previous_page();
            back_focused = false;
        }

        if (IsKeyPressed(KEY_U) && page == Page::Monitors)
            RefreshMonitors(settings, false, status);

        if (IsKeyPressed(KEY_M) && page == Page::Monitors && !AnyRunning(processes)) {
            size_t before = settings.monitors.size();
            AddMonitor(settings, status);
            ClearProcesses(processes);
            if (settings.monitors.size() > before) selected = settings.monitors.size()-1;
        }
        if (IsKeyPressed(KEY_L) && page == Page::Monitors && !AnyRunning(processes)) {
            if (selected < logical_count) {
                std::string connector = settings.monitors[selected].connector;
                settings.monitors.erase(settings.monitors.begin()+static_cast<std::ptrdiff_t>(selected));
                settings.lease_monitors.push_back(DefaultLeaseMonitor(connector, settings.detected_monitors));
                for (auto &l : settings.leases) if (l.target_monitor.empty()) { l.target_monitor = connector; break; }
                selected = settings.monitors.size()+settings.lease_monitors.size()-1;
                status = "Moved " + connector + " to leased monitors.";
            } else {
                size_t before = settings.lease_monitors.size();
                AddLeaseMonitor(settings, status);
                if (settings.lease_monitors.size() > before) selected = settings.monitors.size()+settings.lease_monitors.size()-1;
            }
            ClearProcesses(processes);
        }
        if (IsKeyPressed(KEY_A) && page == Page::Captures && !AnyRunning(processes)) {
            AddCapture(settings); ClearProcesses(processes);
            selected = settings.leases.size()-1; status.clear();
        }

        if (IsKeyPressed(KEY_ENTER) && back_focused) {
            go_previous_page();
            back_focused = false;
        } else if ((IsKeyPressed(KEY_ENTER) || IsKeyPressed(KEY_E)) && !AnyRunning(processes)) {
            if (page == Page::Settings) {
                std::string old = settings.gdctl;
                EditRecord("Global settings", SettingsFields(settings), settings.detected_monitors,
                           settings.lease_monitors, {}, status);
                if (old != settings.gdctl) RefreshMonitors(settings, false, status);
            } else if (page == Page::Monitors && selected < logical_count) {
                EditRecord("Logical monitor", MonitorFields(settings.monitors[selected], settings.detected_monitors),
                           settings.detected_monitors, settings.lease_monitors, {}, status);
            } else if (page == Page::Monitors && selected < monitor_count) {
                size_t i = selected-logical_count;
                std::string old = settings.lease_monitors[i].connector;
                std::set<std::string> excluded;
                for (const auto &m : settings.monitors) excluded.insert(m.connector);
                for (size_t j=0;j<settings.lease_monitors.size();++j) if(j!=i) excluded.insert(settings.lease_monitors[j].connector);
                EditRecord("Lease monitor output", LeaseMonitorFields(settings.lease_monitors[i]),
                           settings.detected_monitors, settings.lease_monitors, excluded, status);
                auto &edited = settings.lease_monitors[i];
                if (edited.connector != old) {
                    auto d = DefaultLeaseMonitor(edited.connector, settings.detected_monitors);
                    edited.width=d.width; edited.height=d.height; edited.refresh=d.refresh;
                    for(auto &l:settings.leases) if(l.target_monitor==old) l.target_monitor=edited.connector;
                }
            } else if (page == Page::Captures && selected < settings.leases.size()) {
                std::set<std::string> excluded;
                for(size_t i=0;i<settings.leases.size();++i)
                    if(i!=selected && !settings.leases[i].target_monitor.empty()) excluded.insert(settings.leases[i].target_monitor);
                EditRecord("Capture input and target", LeaseFields(settings.leases[selected]),
                           settings.detected_monitors, settings.lease_monitors, excluded, status);
            }
            ClearProcesses(processes);
        } else if ((IsKeyPressed(KEY_ENTER) || IsKeyPressed(KEY_E)) && AnyRunning(processes)) {
            status = "Stop captures before editing configuration.";
        }

        if (IsKeyPressed(KEY_D)) {
            if (AnyRunning(processes)) status = "Stop captures before removing a monitor or input.";
            else if (page == Page::Monitors && selected < logical_count) {
                settings.monitors.erase(settings.monitors.begin()+static_cast<std::ptrdiff_t>(selected));
                ClearProcesses(processes); status.clear();
            } else if (page == Page::Monitors && selected < monitor_count) {
                size_t i=selected-logical_count; std::string removed=settings.lease_monitors[i].connector;
                settings.lease_monitors.erase(settings.lease_monitors.begin()+static_cast<std::ptrdiff_t>(i));
                for(auto &l:settings.leases) if(l.target_monitor==removed) l.target_monitor.clear();
                selected=logical_count+(settings.lease_monitors.empty()?0:std::min(i,settings.lease_monitors.size()-1));
                ClearProcesses(processes); status.clear();
            } else if (page == Page::Captures && selected < settings.leases.size()) {
                settings.leases.erase(settings.leases.begin()+static_cast<std::ptrdiff_t>(selected));
                if(selected>=settings.leases.size() && selected>0) --selected;
                ClearProcesses(processes); status.clear();
            }
        }
        if (IsKeyPressed(KEY_G)) {
            if (page != Page::Monitors) status = "Switch to Monitors to apply the display configuration.";
            else if (AnyRunning(processes)) status = "Stop captures before applying a new monitor layout.";
            else if (settings.monitors.empty() && settings.lease_monitors.empty()) status = "Add at least one monitor before applying.";
            else {
                std::string error;
                if (!Validate(settings,error,false)) status=error;
                else if (RunCommand(GdctlArguments(settings)) == 0) {
                    RefreshMonitors(settings,false,status);
                    status = "Monitor layout and lease monitors applied. " + status;
                } else status="gdctl command failed.";
            }
        }
        if (IsKeyPressed(KEY_R)) {
            if (page != Page::Captures) status="Switch to Capture Inputs to start capture.";
            else if (AnyRunning(processes)) status="Capture processes are already running.";
            else if (settings.leases.empty()) status="Add at least one capture input first.";
            else {
                std::string error;
                if (!Validate(settings,error)) status=error;
                else if (!StartCaptures(settings,processes,error)) { status=error; StopCaptures(processes); }
                else { selected=0; status="Started one capture process per input."; }
            }
        }
        if (IsKeyPressed(KEY_S) && AnyRunning(processes)) {
            StopCaptures(processes); status="Stopped all capture processes.";
        }
        if (IsKeyPressed(KEY_Q)) {
            if (AnyRunning(processes)) StopCaptures(processes);
            done = true;
        }
    }
    if (AnyRunning(processes)) StopCaptures(processes);
    ClearProcesses(processes);
    UnloadModernSansFont();
    CloseWindow();
    return 0;
}