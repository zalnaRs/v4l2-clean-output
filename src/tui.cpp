#include <ncurses.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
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

#include <nlohmann/json.hpp>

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

// JSON serialization for LogicalMonitor
void to_json(nlohmann::json &j, const LogicalMonitor &m) {
    j = nlohmann::json{
        {"connector", m.connector},
        {"mode", m.mode},
        {"primary", m.primary},
        {"scale", m.scale},
        {"transform", m.transform},
        {"x", m.x},
        {"y", m.y}
    };
}

void from_json(const nlohmann::json &j, LogicalMonitor &m) {
    j.at("connector").get_to(m.connector);
    j.at("mode").get_to(m.mode);
    j.at("primary").get_to(m.primary);
    j.at("scale").get_to(m.scale);
    j.at("transform").get_to(m.transform);
    j.at("x").get_to(m.x);
    j.at("y").get_to(m.y);
}

// JSON serialization for LeaseMonitor
void to_json(nlohmann::json &j, const LeaseMonitor &m) {
    j = nlohmann::json{
        {"connector", m.connector},
        {"width", m.width},
        {"height", m.height},
        {"refresh", m.refresh}
    };
}

void from_json(const nlohmann::json &j, LeaseMonitor &m) {
    j.at("connector").get_to(m.connector);
    j.at("width").get_to(m.width);
    j.at("height").get_to(m.height);
    j.at("refresh").get_to(m.refresh);
}

// JSON serialization for CaptureLease
void to_json(nlohmann::json &j, const CaptureLease &l) {
    j = nlohmann::json{
        {"target_monitor", l.target_monitor},
        {"video", l.video},
        {"connector", l.connector},
        {"vsync", l.vsync}
    };
}

void from_json(const nlohmann::json &j, CaptureLease &l) {
    j.at("target_monitor").get_to(l.target_monitor);
    j.at("video").get_to(l.video);
    j.at("connector").get_to(l.connector);
    j.at("vsync").get_to(l.vsync);
}

// JSON serialization for DetectedMonitor
void to_json(nlohmann::json &j, const DetectedMonitor &m) {
    j = nlohmann::json{
        {"connector", m.connector},
        {"description", m.description},
        {"mode", m.mode},
        {"modes", m.modes}
    };
}

void from_json(const nlohmann::json &j, DetectedMonitor &m) {
    j.at("connector").get_to(m.connector);
    j.at("description").get_to(m.description);
    j.at("mode").get_to(m.mode);
    j.at("modes").get_to(m.modes);
}

// JSON serialization for Settings
void to_json(nlohmann::json &j, const Settings &s) {
    j = nlohmann::json{
        {"gdctl", s.gdctl},
        {"capture_path", s.capture_path},
        {"default_vsync", s.default_vsync},
        {"monitors", s.monitors},
        {"lease_monitors", s.lease_monitors},
        {"leases", s.leases},
        {"detected_monitors", s.detected_monitors}
    };
}

void from_json(const nlohmann::json &j, Settings &s) {
    j.at("gdctl").get_to(s.gdctl);
    j.at("capture_path").get_to(s.capture_path);
    j.at("default_vsync").get_to(s.default_vsync);
    j.at("monitors").get_to(s.monitors);
    j.at("lease_monitors").get_to(s.lease_monitors);
    j.at("leases").get_to(s.leases);
    if (j.contains("detected_monitors"))
        j.at("detected_monitors").get_to(s.detected_monitors);
}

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

enum class Page { Monitors, Captures, Settings, Profiles };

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

void DrawLine(int row, const std::string &text, bool selected = false)
{
    if (row < 0 || row >= LINES - 3)
        return;
    if (selected)
        attron(A_REVERSE);
    move(row, 2);
    clrtoeol();
    mvaddnstr(row, 2, text.c_str(), std::max(0, COLS - 4));
    if (selected)
        attroff(A_REVERSE);
}

void DrawHeader(Page page, const Settings &settings, const std::string &status)
{
    erase();
    if (LINES < 16 || COLS < 70) {
        mvaddstr(0, 0, "Resize terminal to at least 16 rows x 70 columns.");
        mvaddstr(2, 0, "Press q to quit.");
        refresh();
        return;
    }
    mvaddstr(0, 0, "V4L2 Clean Output - multi-monitor lease manager");
    const std::array<std::string_view, 4> tabs{
        " MONITORS ", " CAPTURE INPUTS ", " SETTINGS ", " PROFILES "};
    int column = 0;
    for (size_t i = 0; i < tabs.size(); ++i) {
        if (static_cast<int>(page) == static_cast<int>(i))
            attron(A_REVERSE | A_BOLD);
        mvaddnstr(1, column, tabs[i].data(), static_cast<int>(tabs[i].size()));
        if (static_cast<int>(page) == static_cast<int>(i))
            attroff(A_REVERSE | A_BOLD);
        column += static_cast<int>(tabs[i].size()) + 1;
        if (i + 1 < tabs.size())
            mvaddch(1, column - 1, '|');
    }
    if (page == Page::Monitors)
        mvprintw(2, 0, "Detected displays: %zu | u refresh modes | Tab: next tab",
                 settings.detected_monitors.size());
    if (page == Page::Monitors)
        mvaddstr(3, 0, "m add logical   l add lease / move logical to lease   e edit   d remove   g apply");
    else if (page == Page::Captures)
        mvaddstr(2, 0, "a add input   e edit input/target   d remove   r start all   s stop all");
    else if (page == Page::Settings)
        mvaddstr(2, 0, "e edit selected global setting   Tab: next tab");
    else
        mvaddstr(2, 0, "n new profile   o load   x delete   Enter load   Tab: next tab");
    mvaddstr(LINES - 3, 0, "Up/Down: select   Tab: switch tab   q: quit");
    if (!status.empty()) {
        move(LINES - 1, 0);
        clrtoeol();
        mvaddnstr(LINES - 1, 0, status.c_str(), COLS - 1);
    }
}

void DrawMonitors(const Settings &settings, size_t selected, size_t top)
{
    const size_t logical_count = settings.monitors.size();
    const size_t lease_count = settings.lease_monitors.size();
    const size_t logical_visible = static_cast<size_t>(std::max(1, (LINES - 12) / 2));
    const size_t lease_visible = static_cast<size_t>(std::max(1, LINES - 12)) -
                                 logical_visible;
    const bool lease_selected = selected >= logical_count;
    const size_t logical_top = !lease_selected ? top : 0;
    const size_t lease_index = lease_selected ? selected - logical_count : 0;
    const size_t lease_top = lease_selected ? top : 0;
    mvaddstr(4, 0, "LOGICAL MONITORS");
    const int logical_start = 5;
    for (size_t i = logical_top;
         i < logical_count && i < logical_top + logical_visible; ++i) {
        const auto &monitor = settings.monitors[i];
        const std::string label =
            monitor.connector + " | " + monitor.mode + " | scale " + monitor.scale +
            " | " + monitor.transform + " | " + monitor.x + "," + monitor.y +
            (monitor.primary == "Yes" ? " | primary" : "");
        DrawLine(logical_start + static_cast<int>(i - logical_top), label,
                 !lease_selected && i == selected);
    }
    if (logical_count == 0)
        DrawLine(logical_start, "(none - m to add from detected monitors)");

    const int lease_header = logical_start + static_cast<int>(logical_visible) + 1;
    mvaddstr(lease_header, 0, "LEASED MONITORS");
    const int lease_start = lease_header + 1;
    for (size_t i = lease_top; i < lease_count && i < lease_top + lease_visible; ++i) {
        const auto &lease = settings.lease_monitors[i];
        const std::string label =
            lease.connector + " | output " + lease.width + "x" + lease.height + "@" +
            lease.refresh;
        DrawLine(lease_start + static_cast<int>(i - lease_top), label,
                 lease_selected && i == lease_index);
    }
    if (lease_count == 0)
        DrawLine(lease_start, "(none - l to add from detected monitors)");
}

void DrawCaptures(const Settings &settings, const std::vector<CaptureProcess> &processes,
                  size_t selected, size_t top)
{
    mvaddstr(4, 0, "Capture processes (one v4l2-clean-output process per entry)");
    const int available = std::max(0, LINES - 10);
    for (size_t i = top; i < settings.leases.size() &&
                          i < top + static_cast<size_t>(available); ++i) {
        const auto &lease = settings.leases[i];
        const auto target = std::find_if(
            settings.lease_monitors.begin(), settings.lease_monitors.end(),
            [&lease](const LeaseMonitor &monitor) {
                return monitor.connector == lease.target_monitor;
            });
        const std::string target_name =
            target == settings.lease_monitors.end() ? "(no monitor assigned)"
                                                    : target->connector + " " +
                                                          target->width + "x" +
                                                          target->height + "@" +
                                                          target->refresh;
        std::string state = "Not started";
        std::string log;
        for (const auto &process : processes) {
            if (process.lease_index == i) {
                state = process.state;
                log = process.last_output;
                break;
            }
        }
        std::string label = std::to_string(i + 1) + ". " + target_name + " <- " +
                            lease.video + " | DRM " + lease.connector +
                            " | vsync " + lease.vsync + " | " + state;
        if (!log.empty())
            label += " | " + log;
        DrawLine(5 + static_cast<int>(i - top), label, i == selected);
    }
    if (settings.leases.empty())
        mvaddstr(5, 2, "(none - press a to add a capture process)");
    if (settings.leases.size() > static_cast<size_t>(available))
        mvprintw(LINES - 4, 0, "Showing %zu-%zu of %zu leases",
                 top + 1, std::min(top + static_cast<size_t>(available),
                                   settings.leases.size()),
                 settings.leases.size());
}

void DrawSettings(const Settings &settings, size_t selected)
{
    mvaddstr(4, 0, "COMMAND PATHS");
    const std::array<std::pair<std::string_view, const std::string *>, 3> fields{{
        {"gdctl executable", &settings.gdctl},
        {"v4l2-clean-output executable", &settings.capture_path},
        {"Default capture vsync", &settings.default_vsync},
    }};
    for (size_t i = 0; i < fields.size(); ++i) {
        DrawLine(6 + static_cast<int>(i), std::string(fields[i].first) + ": " +
                                            *fields[i].second,
                 i == selected);
    }
}

std::vector<std::string> ListProfiles();
void DrawProfiles(const std::vector<std::string> &profiles, size_t selected);

void Draw(Page page, const Settings &settings,
          const std::vector<CaptureProcess> &processes, size_t selected, size_t top,
          const std::string &status)
{
    DrawHeader(page, settings, status);
    if (LINES >= 16 && COLS >= 70) {
        if (page == Page::Monitors)
            DrawMonitors(settings, selected, top);
        else if (page == Page::Captures)
            DrawCaptures(settings, processes, selected, top);
        else if (page == Page::Settings)
            DrawSettings(settings, selected);
        else
            DrawProfiles(ListProfiles(), selected);
    }
    refresh();
}

std::optional<std::string> PromptText(std::string_view prompt)
{
    echo();
    curs_set(1);
    move(LINES - 2, 0);
    clrtoeol();
    addnstr(prompt.data(), std::max(0, COLS - 1));
    std::array<char, 512> input{};
    move(LINES - 2, std::min(static_cast<int>(prompt.size()), COLS - 1));
    timeout(-1);
    const int result = getnstr(input.data(), static_cast<int>(input.size() - 1));
    timeout(200);
    noecho();
    curs_set(0);
    if (result == ERR || input[0] == '\0')
        return std::nullopt;
    return std::string(input.data());
}

std::optional<std::string> ChooseMonitor(
    const std::vector<DetectedMonitor> &detected, const std::set<std::string> &excluded,
    std::string_view title)
{
    std::vector<const DetectedMonitor *> choices;
    for (const auto &monitor : detected) {
        if (!excluded.contains(monitor.connector))
            choices.push_back(&monitor);
    }
    if (choices.empty()) {
        if (!detected.empty())
            return std::nullopt;
        const auto value = PromptText(std::string(title) +
                                      " (no detected monitors; enter connector): ");
        return value;
    }

    size_t selected = 0;
    size_t top = 0;
    while (true) {
        erase();
        mvaddnstr(0, 0, title.data(), std::max(0, COLS - 1));
        mvaddstr(1, 0, "Enter: choose   e: type connector   Esc: cancel");
        const size_t visible = static_cast<size_t>(std::max(1, LINES - 6));
        if (selected < top)
            top = selected;
        else if (selected >= top + visible)
            top = selected - visible + 1;
        for (size_t i = top; i < choices.size() && i < top + visible; ++i) {
            std::string row = choices[i]->connector;
            if (!choices[i]->mode.empty())
                row += " | " + choices[i]->mode;
            if (!choices[i]->description.empty())
                row += " | " + choices[i]->description;
            if (i == selected)
                attron(A_REVERSE);
            mvaddnstr(3 + static_cast<int>(i - top), 2, row.c_str(),
                      std::max(0, COLS - 4));
            if (i == selected)
                attroff(A_REVERSE);
        }
        refresh();
        const int key = getch();
        if (key == KEY_UP)
            selected = selected == 0 ? choices.size() - 1 : selected - 1;
        else if (key == KEY_DOWN)
            selected = (selected + 1) % choices.size();
        else if (key == '\n' || key == KEY_ENTER)
            return choices[selected]->connector;
        else if (key == 'e')
            return PromptText("Monitor connector: ");
        else if (key == 27 || key == 'q')
            return std::nullopt;
    }
}

std::optional<std::string> ChooseLeaseTarget(
    const std::vector<LeaseMonitor> &lease_monitors,
    const std::set<std::string> &excluded, std::string_view title)
{
    std::vector<const LeaseMonitor *> choices;
    for (const auto &monitor : lease_monitors) {
        if (!excluded.contains(monitor.connector))
            choices.push_back(&monitor);
    }
    if (choices.empty())
        return std::nullopt;

    size_t selected = 0;
    size_t top = 0;
    while (true) {
        erase();
        mvaddnstr(0, 0, title.data(), std::max(0, COLS - 1));
        mvaddstr(1, 0, "Enter: choose   Up/Down: select   Esc: cancel");
        const size_t visible = static_cast<size_t>(std::max(1, LINES - 6));
        if (selected < top)
            top = selected;
        else if (selected >= top + visible)
            top = selected - visible + 1;
        for (size_t i = top; i < choices.size() && i < top + visible; ++i) {
            const auto &monitor = *choices[i];
            const std::string row = monitor.connector + " | output " + monitor.width +
                                    "x" + monitor.height + "@" + monitor.refresh;
            if (i == selected)
                attron(A_REVERSE);
            mvaddnstr(3 + static_cast<int>(i - top), 2, row.c_str(),
                      std::max(0, COLS - 4));
            if (i == selected)
                attroff(A_REVERSE);
        }
        refresh();
        const int key = getch();
        if (key == KEY_UP)
            selected = selected == 0 ? choices.size() - 1 : selected - 1;
        else if (key == KEY_DOWN)
            selected = (selected + 1) % choices.size();
        else if (key == '\n' || key == KEY_ENTER)
            return choices[selected]->connector;
        else if (key == 27 || key == 'q')
            return std::nullopt;
    }
}

std::optional<std::string> ChooseMode(
    const std::vector<std::string> &modes, std::string_view current,
    std::string_view connector)
{
    std::vector<std::string> choices = modes;
    if (std::find(choices.begin(), choices.end(), current) == choices.end())
        choices.emplace_back(current);
    choices.emplace_back("Custom mode...");
    size_t selected = 0;
    while (true) {
        erase();
        const std::string title = "Modes for " + std::string(connector);
        mvaddnstr(0, 0, title.c_str(), std::max(0, COLS - 1));
        mvaddstr(1, 0, "Enter: choose   e: enter custom mode   Esc: cancel");
        const size_t visible = static_cast<size_t>(std::max(1, LINES - 6));
        size_t top = selected >= visible ? selected - visible + 1 : 0;
        for (size_t i = top; i < choices.size() && i < top + visible; ++i) {
            std::string label = choices[i];
            if (choices[i] == current)
                label += " (current)";
            if (i == selected)
                attron(A_REVERSE);
            mvaddnstr(3 + static_cast<int>(i - top), 2, label.c_str(),
                      std::max(0, COLS - 4));
            if (i == selected)
                attroff(A_REVERSE);
        }
        refresh();
        const int key = getch();
        if (key == KEY_UP)
            selected = selected == 0 ? choices.size() - 1 : selected - 1;
        else if (key == KEY_DOWN)
            selected = (selected + 1) % choices.size();
        else if (key == '\n' || key == KEY_ENTER) {
            if (choices[selected] == "Custom mode...")
                return PromptText("Custom mode (WIDTHxHEIGHT@HZ): ");
            return choices[selected];
        } else if (key == 'e') {
            return PromptText("Custom mode (WIDTHxHEIGHT@HZ): ");
        } else if (key == 27 || key == 'q') {
            return std::nullopt;
        }
    }
}

void EditField(EditableField field, const std::vector<DetectedMonitor> &detected,
               const std::vector<LeaseMonitor> &lease_monitors,
               const std::set<std::string> &excluded, std::string &status)
{
    if (field.mode_picker) {
        const auto monitor = std::find_if(
            detected.begin(), detected.end(),
            [&field](const DetectedMonitor &candidate) {
                return candidate.connector == *field.mode_connector;
            });
        const auto &modes = monitor == detected.end() ? *field.mode_choices
                                                      : monitor->modes;
        const auto selected =
            ChooseMode(modes, *field.value, *field.mode_connector);
        if (selected) {
            *field.value = *selected;
            status.clear();
        }
        return;
    }
    if (field.lease_picker) {
        const auto selected =
            ChooseLeaseTarget(lease_monitors, excluded, field.name);
        if (selected) {
            *field.value = *selected;
            status.clear();
        }
        return;
    }
    if (field.monitor_picker) {
        const auto selected = ChooseMonitor(detected, excluded, field.name);
        if (selected) {
            *field.value = *selected;
            status.clear();
        }
        return;
    }
    if (field.toggle) {
        if (*field.value == "Yes")
            *field.value = "No";
        else if (*field.value == "No")
            *field.value = "Yes";
        else if (*field.value == "On")
            *field.value = "Off";
        else
            *field.value = "On";
        status.clear();
        return;
    }

    const std::string prompt = std::string(field.name) + " [" + *field.value + "]: ";
    const auto value = PromptText(prompt);
    if (value) {
        *field.value = *value;
        status.clear();
    }
}

void EditRecord(const std::string &title, std::vector<EditableField> fields,
                const std::vector<DetectedMonitor> &detected,
                const std::vector<LeaseMonitor> &lease_monitors,
                const std::set<std::string> &excluded, std::string &status)
{
    size_t selected = 0;
    bool done = false;
    while (!done) {
        erase();
        mvaddnstr(0, 0, title.c_str(), COLS - 1);
        for (size_t i = 0; i < fields.size(); ++i) {
            if (i == selected)
                attron(A_REVERSE);
            mvprintw(2 + static_cast<int>(i), 2, "%.*s: %s",
                     static_cast<int>(fields[i].name.size()), fields[i].name.data(),
                     fields[i].value->c_str());
            if (i == selected)
                attroff(A_REVERSE);
        }
        mvaddstr(LINES - 2, 0, "Up/Down: select  Enter/e: edit  Space: toggle  Esc: back");
        refresh();
        const int key = getch();
        switch (key) {
        case KEY_UP:
            selected = selected == 0 ? fields.size() - 1 : selected - 1;
            break;
        case KEY_DOWN:
            selected = (selected + 1) % fields.size();
            break;
        case '\n':
        case KEY_ENTER:
        case 'e':
            EditField(fields[selected], detected, lease_monitors, excluded, status);
            break;
        case ' ':
            if (fields[selected].toggle)
                EditField(fields[selected], detected, lease_monitors, excluded, status);
            break;
        case 27:
        case 'q':
            done = true;
            break;
        default:
            break;
        }
    }
}

std::vector<EditableField> MonitorFields(LogicalMonitor &monitor,
                                         const std::vector<DetectedMonitor> &detected)
{
    static const std::vector<std::string> no_modes;
    const auto found = std::find_if(
        detected.begin(), detected.end(), [&monitor](const DetectedMonitor &candidate) {
            return candidate.connector == monitor.connector;
        });
    const auto *modes = found == detected.end() ? &no_modes : &found->modes;
    return {
        {"Monitor connector", &monitor.connector, false, true},
        {"Mode", &monitor.mode, false, false, false, true, modes,
         &monitor.connector},
        {"Primary (Yes/No)", &monitor.primary, true},
        {"Scale", &monitor.scale},
        {"Transform", &monitor.transform},
        {"X position", &monitor.x},
        {"Y position", &monitor.y},
    };
}

std::vector<EditableField> LeaseFields(CaptureLease &lease)
{
    return {
        {"Lease monitor output", &lease.target_monitor, false, false, true},
        {"V4L2 video device", &lease.video},
        {"DRM connector ID/name", &lease.connector},
        {"Vsync (On/Off)", &lease.vsync, true},
    };
}

std::vector<EditableField> LeaseMonitorFields(LeaseMonitor &monitor)
{
    return {
        {"Monitor connector", &monitor.connector, false, true},
        {"Output width", &monitor.width},
        {"Output height", &monitor.height},
        {"Output refresh (Hz)", &monitor.refresh},
    };
}

std::vector<EditableField> SettingsFields(Settings &settings)
{
    return {
        {"gdctl executable", &settings.gdctl},
        {"v4l2-clean-output executable", &settings.capture_path},
        {"Default capture vsync (On/Off)", &settings.default_vsync, true},
    };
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

std::filesystem::path ProfileDirectory()
{
    std::error_code error;
    const auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
    if (!error) {
        return executable.parent_path() / "profiles";
    }
    return std::filesystem::path("profiles");
}

void EnsureProfileDirectory()
{
    std::error_code error;
    std::filesystem::create_directories(ProfileDirectory(), error);
}

std::string ProfilePath(const std::string &name)
{
    return (ProfileDirectory() / (name + ".json")).string();
}

std::vector<std::string> ListProfiles()
{
    std::vector<std::string> profiles;
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator(ProfileDirectory(), error)) {
        if (!error && entry.is_regular_file() && entry.path().extension() == ".json") {
            profiles.push_back(entry.path().stem().string());
        }
    }
    std::sort(profiles.begin(), profiles.end());
    return profiles;
}

bool SaveProfile(const Settings &settings, const std::string &name, std::string &status)
{
    EnsureProfileDirectory();
    const auto path = ProfilePath(name);
    try {
        nlohmann::json j = settings;
        std::ofstream file(path);
        if (!file) {
            status = "Failed to open profile file for writing: " + path;
            return false;
        }
        file << j.dump(4);
        status = "Profile '" + name + "' saved.";
        return true;
    } catch (const std::exception &e) {
        status = "Failed to save profile: " + std::string(e.what());
        return false;
    }
}

bool LoadProfile(Settings &settings, const std::string &name, std::string &status)
{
    const auto path = ProfilePath(name);
    if (!std::filesystem::exists(path)) {
        status = "Profile '" + name + "' does not exist.";
        return false;
    }
    try {
        std::ifstream file(path);
        if (!file) {
            status = "Failed to open profile file for reading: " + path;
            return false;
        }
        nlohmann::json j;
        file >> j;
        j.get_to(settings);
        status = "Profile '" + name + "' loaded.";
        return true;
    } catch (const std::exception &e) {
        status = "Failed to load profile: " + std::string(e.what());
        return false;
    }
}

bool DeleteProfile(const std::string &name, std::string &status)
{
    const auto path = ProfilePath(name);
    if (!std::filesystem::exists(path)) {
        status = "Profile '" + name + "' does not exist.";
        return false;
    }
    std::error_code error;
    if (!std::filesystem::remove(path, error)) {
        status = "Failed to delete profile: " + error.message();
        return false;
    }
    status = "Profile '" + name + "' deleted.";
    return true;
}

std::optional<std::string> ChooseProfile(const std::vector<std::string> &profiles,
                                         const std::string &title, bool allow_new)
{
    if (profiles.empty() && !allow_new) {
        mvaddstr(LINES - 2, 0, "No saved profiles. Press 'n' to create one.");
        refresh();
        getch();
        return std::nullopt;
    }

    std::vector<std::string> choices = profiles;
    if (allow_new)
        choices.emplace_back("(create new profile...)");

    size_t selected = 0;
    while (true) {
        erase();
        mvaddnstr(0, 0, title.c_str(), COLS - 1);
        mvaddstr(1, 0, "Enter: select   n: new profile   d: delete   Esc: cancel");
        const size_t visible = static_cast<size_t>(std::max(1, LINES - 6));
        size_t top = selected >= visible ? selected - visible + 1 : 0;
        for (size_t i = top; i < choices.size() && i < top + visible; ++i) {
            std::string label = choices[i];
            if (i == selected)
                attron(A_REVERSE);
            mvaddnstr(3 + static_cast<int>(i - top), 2, label.c_str(),
                      std::max(0, COLS - 4));
            if (i == selected)
                attroff(A_REVERSE);
        }
        refresh();
        const int key = getch();
        if (key == KEY_UP)
            selected = selected == 0 ? choices.size() - 1 : selected - 1;
        else if (key == KEY_DOWN)
            selected = (selected + 1) % choices.size();
        else if (key == '\n' || key == KEY_ENTER) {
            if (choices[selected] == "(create new profile...)") {
                const auto name = PromptText("New profile name: ");
                if (name && !name->empty())
                    return name;
            } else {
                return choices[selected];
            }
        } else if (key == 'n' && allow_new) {
            const auto name = PromptText("New profile name: ");
            if (name && !name->empty())
                return name;
        } else if (key == 'd' && !profiles.empty() && selected < profiles.size()) {
            const auto confirm = PromptText("Delete '" + profiles[selected] + "'? (y/N): ");
            if (confirm && (*confirm == "y" || *confirm == "Y")) {
                std::string status;
                if (DeleteProfile(profiles[selected], status)) {
                    // Refresh the list
                    return ChooseProfile(ListProfiles(), title, allow_new);
                }
            }
        } else if (key == 27 || key == 'q') {
            return std::nullopt;
        }
    }
}

void DrawProfiles(const std::vector<std::string> &profiles, size_t selected)
{
    mvaddstr(4, 0, "SAVED PROFILES");
    const int available = std::max(0, LINES - 10);
    for (size_t i = 0; i < profiles.size() &&
                       i < static_cast<size_t>(available); ++i) {
        std::string label = profiles[i];
        DrawLine(5 + static_cast<int>(i), label, i == selected);
    }
    if (profiles.empty())
        mvaddstr(5, 2, "(no saved profiles - press 'n' to create)");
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
    def_prog_mode();
    endwin();
    std::cout << "\nRunning:";
    for (const auto &arg : args)
        std::cout << ' ' << std::quoted(arg);
    std::cout << "\n\n";
    std::cout.flush();

    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (const auto &arg : args)
        argv.push_back(const_cast<char *>(arg.c_str()));
    argv.push_back(nullptr);

    const pid_t child = fork();
    if (child == -1) {
        std::perror("fork");
        std::cout << "Press Enter to return to the TUI.";
        std::cin.get();
        reset_prog_mode();
        clear();
        refresh();
        return -1;
    }
    if (child == 0) {
        execvp(argv[0], argv.data());
        std::perror(args.front().c_str());
        _exit(127);
    }

    int status = 0;
    while (waitpid(child, &status, 0) == -1) {
        if (errno == EINTR)
            continue;
        std::perror("waitpid");
        status = -1;
        break;
    }
    std::cout << "\nCommand ";
    if (status == -1)
        std::cout << "could not be monitored.";
    else if (WIFEXITED(status))
        std::cout << "exited with status " << WEXITSTATUS(status) << '.';
    else if (WIFSIGNALED(status))
        std::cout << "was stopped by signal " << WTERMSIG(status) << '.';
    else
        std::cout << "finished.";
    std::cout << "\nPress Enter to return to the TUI.";
    std::cout.flush();
    std::cin.get();

    interrupted = 0;
    reset_prog_mode();
    clear();
    refresh();
    return status == -1 ? -1 : (WIFEXITED(status) ? WEXITSTATUS(status) : 128);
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
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        std::cerr << "v4l2-clean-output-tui requires an interactive terminal.\n";
        return 2;
    }

    std::signal(SIGINT, HandleInterrupt);
    Settings settings = DefaultSettings(argv[0]);
    std::vector<CaptureProcess> processes;
    initscr();
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    curs_set(0);
    timeout(200);

    Page page = Page::Monitors;
    size_t selected = 0;
    size_t top = 0;
    std::string status;
    RefreshMonitors(settings, true, status);
    bool done = false;
    while (!done) {
        UpdateProcesses(processes);
        const size_t logical_count = settings.monitors.size();
        const size_t monitor_count = logical_count + settings.lease_monitors.size();
        const size_t profile_count = ListProfiles().size();
        const size_t count = page == Page::Monitors
                                 ? monitor_count
                             : page == Page::Captures
                                 ? settings.leases.size()
                             : page == Page::Settings
                                 ? 3
                                 : profile_count;
        if (count == 0)
            selected = 0;
        else if (selected >= count)
            selected = count - 1;

        size_t visible = static_cast<size_t>(std::max(1, LINES - 10));
        size_t selected_in_list = selected;
        if (page == Page::Monitors) {
            const size_t logical_visible =
                static_cast<size_t>(std::max(1, (LINES - 12) / 2));
            const size_t lease_visible =
                static_cast<size_t>(std::max(1, LINES - 12)) - logical_visible;
            const bool on_lease_list = selected >= logical_count;
            selected_in_list = on_lease_list ? selected - logical_count : selected;
            visible = on_lease_list ? lease_visible : logical_visible;
        }
        if (selected_in_list < top)
            top = selected_in_list;
        else if (selected_in_list >= top + visible)
            top = selected_in_list - visible + 1;
        Draw(page, settings, processes, selected, top, status);

        const int key = getch();
        if (interrupted) {
            interrupted = 0;
            if (AnyRunning(processes))
                StopCaptures(processes);
            else
                done = true;
            status = "Interrupted.";
            continue;
        }
        switch (key) {
        case ERR:
            break;
        case KEY_UP:
            if (count > 0)
                selected = selected == 0 ? count - 1 : selected - 1;
            break;
        case KEY_DOWN:
            if (count > 0)
                selected = (selected + 1) % count;
            break;
        case '\t':
            page = page == Page::Monitors
                       ? Page::Captures
                   : page == Page::Captures ? Page::Settings
                   : page == Page::Settings ? Page::Profiles : Page::Monitors;
            selected = 0;
            top = 0;
            break;
        case 'u':
            if (page == Page::Monitors)
                RefreshMonitors(settings, false, status);
            break;
        case 'm':
            if (page == Page::Monitors && !AnyRunning(processes)) {
                const size_t previous = settings.monitors.size();
                AddMonitor(settings, status);
                ClearProcesses(processes);
                if (settings.monitors.size() != previous)
                    selected = settings.monitors.size() - 1;
                top = 0;
            }
            break;
        case 'l':
            if (page == Page::Monitors && !AnyRunning(processes)) {
                if (selected < logical_count) {
                    const std::string connector = settings.monitors[selected].connector;
                    settings.monitors.erase(settings.monitors.begin() +
                                            static_cast<std::ptrdiff_t>(selected));
                    settings.lease_monitors.push_back(DefaultLeaseMonitor(
                        connector, settings.detected_monitors));
                    for (auto &lease : settings.leases) {
                        if (lease.target_monitor.empty()) {
                            lease.target_monitor = connector;
                            break;
                        }
                    }
                    selected = settings.monitors.size() +
                               settings.lease_monitors.size() - 1;
                    status = "Moved " + connector + " to leased monitors.";
                } else {
                    const size_t previous = settings.lease_monitors.size();
                    AddLeaseMonitor(settings, status);
                    if (settings.lease_monitors.size() != previous)
                        selected = settings.monitors.size() +
                                   settings.lease_monitors.size() - 1;
                }
                ClearProcesses(processes);
                top = 0;
            }
            break;
        case 'a':
            if (page == Page::Captures && !AnyRunning(processes)) {
                AddCapture(settings);
                ClearProcesses(processes);
                selected = settings.leases.size() - 1;
                status.clear();
                top = 0;
            }
            break;
        case 'n':
            if (page == Page::Profiles && !AnyRunning(processes)) {
                const auto name = PromptText("New profile name: ");
                if (name && !name->empty()) {
                    if (SaveProfile(settings, *name, status)) {
                        selected = ListProfiles().size() - 1;
                    }
                }
            }
            break;
        case 'o':
            if (page == Page::Profiles && !AnyRunning(processes)) {
                const auto profiles = ListProfiles();
                if (!profiles.empty() && selected < profiles.size()) {
                    if (LoadProfile(settings, profiles[selected], status)) {
                        // Refresh monitors after loading profile
                        RefreshMonitors(settings, false, status);
                        ClearProcesses(processes);
                    }
                }
            }
            break;
        case 'x':
            if (page == Page::Profiles && !AnyRunning(processes)) {
                const auto profiles = ListProfiles();
                if (!profiles.empty() && selected < profiles.size()) {
                    const auto confirm = PromptText("Delete '" + profiles[selected] + "'? (y/N): ");
                    if (confirm && (*confirm == "y" || *confirm == "Y")) {
                        if (DeleteProfile(profiles[selected], status)) {
                            if (selected >= ListProfiles().size() && selected > 0)
                                --selected;
                        }
                    }
                }
            }
            break;
        case 'e':
        case '\n':
        case KEY_ENTER:
            if (AnyRunning(processes)) {
                status = "Stop captures before editing configuration.";
            } else if (page == Page::Settings) {
                const std::string previous_gdctl = settings.gdctl;
                EditRecord("Global settings", SettingsFields(settings),
                           settings.detected_monitors, settings.lease_monitors, {}, status);
                if (settings.gdctl != previous_gdctl)
                    RefreshMonitors(settings, false, status);
                ClearProcesses(processes);
            } else if (page == Page::Monitors && selected < logical_count) {
                EditRecord("Logical monitor",
                           MonitorFields(settings.monitors[selected],
                                         settings.detected_monitors),
                           settings.detected_monitors, settings.lease_monitors, {}, status);
                ClearProcesses(processes);
            } else if (page == Page::Monitors && selected < monitor_count) {
                const size_t lease_index = selected - logical_count;
                const std::string previous_connector =
                    settings.lease_monitors[lease_index].connector;
                std::set<std::string> excluded;
                for (const auto &monitor : settings.monitors)
                    excluded.insert(monitor.connector);
                for (size_t i = 0; i < settings.lease_monitors.size(); ++i) {
                    if (i != lease_index)
                        excluded.insert(settings.lease_monitors[i].connector);
                }
                EditRecord("Lease monitor output",
                           LeaseMonitorFields(settings.lease_monitors[lease_index]),
                           settings.detected_monitors, settings.lease_monitors,
                           excluded, status);
                const auto &edited = settings.lease_monitors[lease_index];
                if (edited.connector != previous_connector) {
                    const auto defaults =
                        DefaultLeaseMonitor(edited.connector, settings.detected_monitors);
                    settings.lease_monitors[lease_index].width = defaults.width;
                    settings.lease_monitors[lease_index].height = defaults.height;
                    settings.lease_monitors[lease_index].refresh = defaults.refresh;
                    for (auto &lease : settings.leases) {
                        if (lease.target_monitor == previous_connector)
                            lease.target_monitor = edited.connector;
                    }
                }
                ClearProcesses(processes);
            } else if (page == Page::Captures && selected < settings.leases.size()) {
                std::set<std::string> excluded;
                for (size_t i = 0; i < settings.leases.size(); ++i) {
                    if (i != selected && !settings.leases[i].target_monitor.empty())
                        excluded.insert(settings.leases[i].target_monitor);
                }
                EditRecord("Capture input and target",
                           LeaseFields(settings.leases[selected]),
                           settings.detected_monitors, settings.lease_monitors,
                           excluded, status);
                ClearProcesses(processes);
            } else if (page == Page::Profiles) {
                const auto profiles = ListProfiles();
                if (!profiles.empty() && selected < profiles.size()) {
                    if (LoadProfile(settings, profiles[selected], status)) {
                        RefreshMonitors(settings, false, status);
                        ClearProcesses(processes);
                    }
                }
            }
            break;
        case 'd':
            if (AnyRunning(processes)) {
                status = "Stop captures before removing a monitor or input.";
            } else if (page == Page::Monitors && selected < logical_count) {
                settings.monitors.erase(settings.monitors.begin() +
                                        static_cast<std::ptrdiff_t>(selected));
                ClearProcesses(processes);
                status.clear();
            } else if (page == Page::Monitors && selected < monitor_count) {
                const size_t lease_index = selected - logical_count;
                const std::string removed =
                    settings.lease_monitors[lease_index].connector;
                settings.lease_monitors.erase(settings.lease_monitors.begin() +
                                              static_cast<std::ptrdiff_t>(lease_index));
                for (auto &lease : settings.leases) {
                    if (lease.target_monitor == removed)
                        lease.target_monitor.clear();
                }
                selected = logical_count +
                           std::min(lease_index, settings.lease_monitors.empty()
                                                     ? size_t{0}
                                                     : settings.lease_monitors.size() - 1);
                ClearProcesses(processes);
                status.clear();
            } else if (page == Page::Captures && selected < settings.leases.size()) {
                settings.leases.erase(settings.leases.begin() +
                                      static_cast<std::ptrdiff_t>(selected));
                if (selected >= settings.leases.size() && selected > 0)
                    --selected;
                ClearProcesses(processes);
                status.clear();
            } else if (page == Page::Settings) {
                status = "Global settings cannot be removed.";
            }
            top = 0;
            break;
        case 'g':
            if (page != Page::Monitors) {
                status = "Switch to Monitors to apply the display configuration.";
                break;
            }
            if (AnyRunning(processes)) {
                status = "Stop captures before applying a new monitor layout.";
                break;
            }
            if (settings.monitors.empty() && settings.lease_monitors.empty()) {
                status = "Add at least one logical or lease monitor before applying.";
                break;
            }
            {
                std::string error;
                if (!Validate(settings, error, false)) {
                    status = error;
                    break;
                }
                const int result = RunCommand(GdctlArguments(settings));
                if (result == 0) {
                    RefreshMonitors(settings, false, status);
                    status = "Monitor layout and lease monitors applied. " + status;
                } else {
                    status = "gdctl command failed.";
                }
            }
            break;
        case 'r':
            if (page != Page::Captures) {
                status = "Switch to Capture Inputs to start capture.";
                break;
            }
            if (AnyRunning(processes)) {
                status = "Capture processes are already running.";
                break;
            }
            if (settings.leases.empty()) {
                status = "Add at least one capture input first.";
                break;
            }
            {
                std::string error;
                if (!Validate(settings, error)) {
                    status = error;
                    break;
                }
                if (!StartCaptures(settings, processes, error)) {
                    status = error;
                    StopCaptures(processes);
                } else {
                    selected = 0;
                    top = 0;
                    status = "Started one capture process per input.";
                }
            }
            break;
        case 's':
            if (AnyRunning(processes)) {
                StopCaptures(processes);
                status = "Stopped all capture processes.";
            }
            break;
        case 'q':
        case 'Q':
            if (AnyRunning(processes))
                StopCaptures(processes);
            done = true;
            break;
        default:
            break;
        }
    }
    endwin();
    return 0;
}
