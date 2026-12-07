use ncurses::*;
use serde::{Deserialize, Serialize};
use std::collections::HashSet;
use std::env;
use std::fs;
use std::io::{self, Read};
use std::path::PathBuf;
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{self, Receiver};
use std::thread;
use std::time::{Duration, Instant};

static INTERRUPTED: AtomicBool = AtomicBool::new(false);

extern "C" fn handle_interrupt(_: libc::c_int) {
    INTERRUPTED.store(true, Ordering::Relaxed);
}

#[derive(Clone, Debug, Default, Serialize, Deserialize)]
#[serde(default)]
struct LogicalMonitor {
    connector: String,
    mode: String,
    primary: String,
    scale: String,
    transform: String,
    x: String,
    y: String,
}

#[derive(Clone, Debug, Default, Serialize, Deserialize)]
#[serde(default)]
struct CaptureLease {
    target_monitor: String,
    video: String,
    connector: String,
    vsync: String,
}

#[derive(Clone, Debug, Default, Serialize, Deserialize)]
#[serde(default)]
struct LeaseMonitor {
    connector: String,
    width: String,
    height: String,
    refresh: String,
}

#[derive(Clone, Debug, Default, Serialize, Deserialize)]
#[serde(default)]
struct DetectedMonitor {
    connector: String,
    description: String,
    mode: String,
    modes: Vec<String>,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(default)]
struct Settings {
    gdctl: String,
    capture_path: String,
    default_vsync: String,
    monitors: Vec<LogicalMonitor>,
    lease_monitors: Vec<LeaseMonitor>,
    leases: Vec<CaptureLease>,
    detected_monitors: Vec<DetectedMonitor>,
}

impl Default for Settings {
    fn default() -> Self {
        Self {
            gdctl: "gdctl".into(),
            capture_path: default_capture_path(),
            default_vsync: "On".into(),
            monitors: Vec::new(),
            lease_monitors: Vec::new(),
            leases: vec![CaptureLease {
                target_monitor: String::new(),
                video: "/dev/video0".into(),
                connector: "connector:466".into(),
                vsync: "On".into(),
            }],
            detected_monitors: Vec::new(),
        }
    }
}

struct CaptureProcess {
    index: usize,
    child: Child,
    output: Receiver<String>,
    state: String,
    last_output: String,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Page {
    Monitors,
    Captures,
    Settings,
    Profiles,
}

impl Page {
    fn next(self) -> Self {
        match self {
            Self::Monitors => Self::Captures,
            Self::Captures => Self::Settings,
            Self::Settings => Self::Profiles,
            Self::Profiles => Self::Monitors,
        }
    }

    fn index(self) -> usize {
        match self {
            Self::Monitors => 0,
            Self::Captures => 1,
            Self::Settings => 2,
            Self::Profiles => 3,
        }
    }
}

fn default_capture_path() -> String {
    env::current_exe()
        .ok()
        .and_then(|path| path.parent().map(|parent| parent.join("v4l2-clean-output")))
        .filter(|path| path.exists())
        .map(|path| path.to_string_lossy().into_owned())
        .unwrap_or_else(|| "v4l2-clean-output".into())
}

fn profile_directory() -> PathBuf {
    env::current_exe()
        .ok()
        .and_then(|path| path.parent().map(|parent| parent.join("profiles")))
        .unwrap_or_else(|| PathBuf::from("profiles"))
}

fn profile_path(name: &str) -> Result<PathBuf, String> {
    if name.is_empty()
        || !name
            .chars()
            .all(|ch| ch.is_ascii_alphanumeric() || matches!(ch, '-' | '_' | '.'))
        || name == "."
        || name == ".."
    {
        return Err("Profile names may contain only letters, numbers, '.', '_' and '-'.".into());
    }
    Ok(profile_directory().join(format!("{name}.json")))
}

fn parse_modes(text: &str) -> Vec<String> {
    let bytes = text.as_bytes();
    let mut modes = Vec::new();
    let mut i = 0;
    while i < bytes.len() {
        if !bytes[i].is_ascii_digit() {
            i += 1;
            continue;
        }
        let start = i;
        while i < bytes.len() && bytes[i].is_ascii_digit() {
            i += 1;
        }
        if i >= bytes.len() || bytes[i] != b'x' {
            continue;
        }
        i += 1;
        let height_start = i;
        while i < bytes.len() && bytes[i].is_ascii_digit() {
            i += 1;
        }
        if i == height_start || i >= bytes.len() || bytes[i] != b'@' {
            continue;
        }
        i += 1;
        let rate_start = i;
        while i < bytes.len() && (bytes[i].is_ascii_digit() || bytes[i] == b'.') {
            i += 1;
        }
        if i > rate_start {
            let mode = String::from_utf8_lossy(&bytes[start..i]).into_owned();
            if !modes.contains(&mode) {
                modes.push(mode);
            }
        }
    }
    modes
}

fn parse_detected_monitors(
    text: &str,
    logical_monitors: &mut Vec<LogicalMonitor>,
) -> (Vec<DetectedMonitor>, bool) {
    let mut detected: Vec<DetectedMonitor> = Vec::new();
    let mut logical_section = false;
    let mut waiting_for_mode = false;
    let mut current_monitor = None;
    let mut parsed_logical: Vec<LogicalMonitor> = Vec::new();
    let mut member_counts = Vec::new();
    let mut current_logical = None;
    let mut reading_members = false;

    for line in text.lines() {
        if line.contains("Logical monitors:") {
            logical_section = true;
            waiting_for_mode = false;
            continue;
        }
        if !logical_section {
            if let Some(marker) = line.find("Monitor ") {
                if !line.contains("Logical monitor") {
                    let name_start = marker + "Monitor ".len();
                    let name_end = line[name_start..]
                        .find([' ', '('])
                        .map(|end| name_start + end)
                        .unwrap_or(line.len());
                    if name_end > name_start {
                        let description = line[name_end..]
                            .find('(')
                            .and_then(|start| {
                                line[name_end + start + 1..].find(')').map(|end| {
                                    line[name_end + start + 1..name_end + start + 1 + end]
                                        .to_owned()
                                })
                            })
                            .unwrap_or_default();
                        detected.push(DetectedMonitor {
                            connector: line[name_start..name_end].to_owned(),
                            description,
                            ..DetectedMonitor::default()
                        });
                        current_monitor = Some(detected.len() - 1);
                        waiting_for_mode = false;
                    }
                }
            }
            if line.contains("Current mode") {
                waiting_for_mode = true;
            } else {
                let modes = parse_modes(line);
                if let Some(index) = current_monitor {
                    if let Some(monitor) = detected.get_mut(index) {
                        for mode in &modes {
                            if !monitor.modes.contains(mode) {
                                monitor.modes.push(mode.clone());
                            }
                        }
                        if waiting_for_mode {
                            monitor.mode = modes.first().cloned().unwrap_or_default();
                        }
                    }
                }
                if waiting_for_mode {
                    waiting_for_mode = false;
                }
            }
            continue;
        }

        if line.contains("Logical monitor #") {
            parsed_logical.push(LogicalMonitor {
                scale: "1".into(),
                transform: "normal".into(),
                primary: "No".into(),
                x: "0".into(),
                y: "0".into(),
                ..LogicalMonitor::default()
            });
            member_counts.push(0usize);
            current_logical = Some(parsed_logical.len() - 1);
            reading_members = false;
            continue;
        }
        let Some(index) = current_logical else {
            continue;
        };
        let logical = &mut parsed_logical[index];
        if let Some(start) = line.find("Position: (") {
            let point = &line[start + "Position: (".len()..];
            if let Some(end) = point.find(')') {
                let parts: Vec<_> = point[..end].split(',').map(str::trim).collect();
                if parts.len() == 2
                    && parts[0].parse::<i32>().is_ok()
                    && parts[1].parse::<i32>().is_ok()
                {
                    logical.x = parts[0].into();
                    logical.y = parts[1].into();
                }
            }
        }
        if let Some(start) = line.find("Scale:") {
            logical.scale = line[start + 6..]
                .split_whitespace()
                .next()
                .unwrap_or("1")
                .into();
        }
        if let Some(start) = line.find("Transform:") {
            logical.transform = line[start + 10..]
                .split_whitespace()
                .next()
                .unwrap_or("normal")
                .into();
        }
        if let Some(start) = line.find("Primary:") {
            logical.primary = if line[start..].contains("yes") {
                "Yes"
            } else {
                "No"
            }
            .into();
        }
        if let Some(start) = line.find("Monitors: (") {
            if let Some(end) = line[start + 11..].find(')') {
                member_counts[index] = line[start + 11..start + 11 + end]
                    .parse::<usize>()
                    .unwrap_or(0);
                reading_members = member_counts[index] > 0;
            }
            continue;
        }
        if reading_members {
            for monitor in &detected {
                if let Some(found) = line.find(&monitor.connector) {
                    let after = found + monitor.connector.len();
                    if after == line.len()
                        || line[after..].starts_with(' ')
                        || line[after..].starts_with('(')
                    {
                        logical.connector = monitor.connector.clone();
                        logical.mode = monitor.mode.clone();
                        reading_members = false;
                        break;
                    }
                }
            }
        }
    }

    logical_monitors.clear();
    let layout_supported = !parsed_logical.is_empty()
        && member_counts.iter().all(|count| *count == 1)
        && parsed_logical
            .iter()
            .all(|monitor| !monitor.connector.is_empty());
    if layout_supported {
        *logical_monitors = parsed_logical;
    }
    (detected, layout_supported)
}

fn run_capture(args: &[String]) -> Result<String, String> {
    let output = Command::new(&args[0])
        .args(&args[1..])
        .output()
        .map_err(|error| format!("Unable to run {}: {error}", args[0]))?;
    let text = String::from_utf8_lossy(&output.stdout).into_owned();
    if output.status.success() {
        Ok(text)
    } else {
        let error = String::from_utf8_lossy(&output.stderr);
        Err(if error.trim().is_empty() {
            text
        } else {
            error.into_owned()
        })
    }
}

fn refresh_monitors(settings: &mut Settings, seed_layout: bool) -> Result<String, String> {
    let output = run_capture(&[settings.gdctl.clone(), "show".into()])
        .map_err(|error| format!("gdctl show failed: {error}"))?;
    let mut layout = Vec::new();
    let (mut detected, layout_supported) = parse_detected_monitors(&output, &mut layout);
    if detected.is_empty() {
        return Err("gdctl show returned no physical monitor connectors.".into());
    }
    let mut modes_status = String::new();
    match run_capture(&[settings.gdctl.clone(), "show".into(), "--modes".into()]) {
        Ok(modes_output) => {
            let (mode_monitors, _) = parse_detected_monitors(&modes_output, &mut Vec::new());
            for monitor in &mut detected {
                if let Some(found) = mode_monitors
                    .iter()
                    .find(|candidate| candidate.connector == monitor.connector)
                {
                    for mode in &found.modes {
                        if !monitor.modes.contains(mode) {
                            monitor.modes.push(mode.clone());
                        }
                    }
                    if monitor.mode.is_empty() {
                        monitor.mode.clone_from(&found.mode);
                    }
                }
            }
        }
        Err(error) => modes_status = format!(" Mode query failed: {error}"),
    }
    settings.detected_monitors = detected;
    if seed_layout {
        settings.monitors = if layout_supported { layout } else { Vec::new() };
    }
    let mut status = format!(
        "Discovered {} monitors and queried available modes.",
        settings.detected_monitors.len()
    );
    status.push_str(&modes_status);
    if seed_layout && !layout_supported {
        status.push_str(" Existing mirrored/empty logical groups need manual setup.");
    }
    Ok(status)
}

fn gdctl_arguments(settings: &Settings) -> Vec<String> {
    let mut args = vec![settings.gdctl.clone(), "set".into()];
    for monitor in &settings.monitors {
        args.push("--logical-monitor".into());
        if monitor.primary == "Yes" {
            args.push("--primary".into());
        }
        args.extend([
            "--monitor".into(),
            monitor.connector.clone(),
            "--scale".into(),
            monitor.scale.clone(),
            "--transform".into(),
            monitor.transform.clone(),
            "--mode".into(),
            monitor.mode.clone(),
            "--x".into(),
            monitor.x.clone(),
            "--y".into(),
            monitor.y.clone(),
        ]);
    }
    for monitor in &settings.lease_monitors {
        args.extend(["--for-lease-monitor".into(), monitor.connector.clone()]);
    }
    args
}

fn capture_arguments(settings: &Settings, lease: &CaptureLease) -> Option<Vec<String>> {
    let target = settings
        .lease_monitors
        .iter()
        .find(|monitor| monitor.connector == lease.target_monitor)?;
    Some(vec![
        settings.capture_path.clone(),
        "--video".into(),
        lease.video.clone(),
        "--connector".into(),
        lease.connector.clone(),
        "--width".into(),
        target.width.clone(),
        "--height".into(),
        target.height.clone(),
        "--refresh".into(),
        target.refresh.clone(),
        "--vsync".into(),
        if lease.vsync == "On" {
            "on".into()
        } else {
            "off".into()
        },
    ])
}

fn validate(settings: &Settings, validate_captures: bool) -> Result<(), String> {
    if settings.gdctl.is_empty() || (validate_captures && settings.capture_path.is_empty()) {
        return Err("Command executable paths cannot be empty.".into());
    }
    let mut monitor_connectors = HashSet::new();
    let mut primary_count = 0;
    for monitor in &settings.monitors {
        if monitor.connector.is_empty()
            || monitor.mode.is_empty()
            || monitor.scale.is_empty()
            || monitor.x.parse::<i32>().is_err()
            || monitor.y.parse::<i32>().is_err()
        {
            return Err(
                "Every logical monitor needs a connector, mode, scale, and valid X/Y positions."
                    .into(),
            );
        }
        if !monitor_connectors.insert(monitor.connector.as_str()) {
            return Err("A logical monitor connector is configured more than once.".into());
        }
        primary_count += usize::from(monitor.primary == "Yes");
    }
    if primary_count > 1 {
        return Err("Only one logical monitor can be marked primary.".into());
    }

    let mut lease_monitors = HashSet::new();
    for monitor in &settings.lease_monitors {
        if monitor.connector.is_empty()
            || !is_positive(&monitor.width)
            || !is_positive(&monitor.height)
            || !is_positive(&monitor.refresh)
        {
            return Err(
                "Every lease monitor needs a connector and positive output width, height, and refresh rate."
                    .into(),
            );
        }
        if !lease_monitors.insert(monitor.connector.as_str()) {
            return Err("A monitor for lease is listed more than once.".into());
        }
        if monitor_connectors.contains(monitor.connector.as_str()) {
            return Err(
                "A monitor cannot be both in the logical layout and available for lease.".into(),
            );
        }
    }
    if !validate_captures {
        return Ok(());
    }
    let mut assigned_monitors = HashSet::new();
    let mut assigned_connectors = HashSet::new();
    for lease in &settings.leases {
        if lease.video.is_empty() || lease.connector.is_empty() || lease.target_monitor.is_empty() {
            return Err(
                "Every capture needs a target lease monitor, video input, and DRM connector."
                    .into(),
            );
        }
        if !lease_monitors.contains(lease.target_monitor.as_str()) {
            return Err("A capture target must be selected from the lease monitors.".into());
        }
        if !assigned_monitors.insert(lease.target_monitor.as_str()) {
            return Err("A lease monitor can only be assigned to one capture input.".into());
        }
        if !assigned_connectors.insert(lease.connector.as_str()) {
            return Err("A DRM connector is assigned to more than one capture process.".into());
        }
    }
    Ok(())
}

fn is_positive(value: &str) -> bool {
    value.parse::<u32>().is_ok_and(|number| number > 0)
}

fn draw_line(row: i32, text: &str, selected: bool, lines: i32, columns: i32) {
    if row < 0 || row >= lines - 3 {
        return;
    }
    if selected {
        attron(A_REVERSE);
    }
    mv(row, 2);
    clrtoeol();
    let _ = mvaddnstr(row, 2, text, (columns - 4).max(0));
    if selected {
        attroff(A_REVERSE);
    }
}

fn dimensions() -> (i32, i32) {
    let mut lines = 0;
    let mut columns = 0;
    getmaxyx(stdscr(), &mut lines, &mut columns);
    (lines, columns)
}

#[allow(unused_must_use)]
fn draw_header(page: Page, settings: &Settings, status: &str, lines: i32, columns: i32) {
    erase();
    if lines < 16 || columns < 70 {
        mvaddstr(0, 0, "Resize terminal to at least 16 rows x 70 columns.");
        mvaddstr(2, 0, "Press q to quit.");
        return;
    }
    mvaddstr(0, 0, "V4L2 Clean Output - multi-monitor lease manager");
    let tabs = [" MONITORS ", " CAPTURE INPUTS ", " SETTINGS ", " PROFILES "];
    let mut column = 0;
    for (index, tab) in tabs.iter().enumerate() {
        if index == page.index() {
            attron(A_REVERSE | A_BOLD);
        }
        mvaddnstr(1, column, tab, tab.len() as i32);
        if index == page.index() {
            attroff(A_REVERSE | A_BOLD);
        }
        column += tab.len() as i32 + 1;
        if index + 1 < tabs.len() {
            mvaddch(1, column - 1, '|' as u32);
        }
    }
    match page {
        Page::Monitors => {
            mvprintw(
                2,
                0,
                &format!(
                    "Detected displays: {} | u refresh modes | Tab: next tab",
                    settings.detected_monitors.len()
                ),
            );
            mvaddstr(
                3,
                0,
                "m add logical   l add lease / move logical to lease   e edit   d remove   g apply",
            );
        }
        Page::Captures => {
            mvaddstr(
                2,
                0,
                "a add input   e edit input/target   d remove   r start all   s stop all",
            );
        }
        Page::Settings => {
            mvaddstr(2, 0, "e edit selected global setting   Tab: next tab");
        }
        Page::Profiles => {
            mvaddstr(2, 0, "n save profile   o load   x delete   Enter load");
        }
    }
    mvaddstr(lines - 3, 0, "Up/Down: select   Tab: switch tab   q: quit");
    if !status.is_empty() {
        mv(lines - 1, 0);
        clrtoeol();
        let _ = mvaddnstr(lines - 1, 0, status, columns - 1);
    }
}

#[allow(unused_must_use)]
fn draw_monitors(settings: &Settings, selected: usize, top: usize, lines: i32, columns: i32) {
    let logical_count = settings.monitors.len();
    let logical_visible = ((lines - 12) / 2).max(1) as usize;
    let lease_visible = ((lines - 12).max(1) as usize).saturating_sub(logical_visible);
    let lease_selected = selected >= logical_count;
    mvaddstr(4, 0, "LOGICAL MONITORS");
    for index in top..logical_count.min(top + logical_visible) {
        let monitor = &settings.monitors[index];
        let label = format!(
            "{} | {} | scale {} | {} | {},{}{}",
            monitor.connector,
            monitor.mode,
            monitor.scale,
            monitor.transform,
            monitor.x,
            monitor.y,
            if monitor.primary == "Yes" {
                " | primary"
            } else {
                ""
            }
        );
        draw_line(
            5 + (index - top) as i32,
            &label,
            !lease_selected && index == selected,
            lines,
            columns,
        );
    }
    if logical_count == 0 {
        draw_line(
            5,
            "(none - m to add from detected monitors)",
            false,
            lines,
            columns,
        );
    }
    let lease_header = 6 + logical_visible as i32;
    mvaddstr(lease_header, 0, "LEASED MONITORS");
    let lease_top = if lease_selected { top } else { 0 };
    for index in lease_top..settings.lease_monitors.len().min(lease_top + lease_visible) {
        let monitor = &settings.lease_monitors[index];
        let label = format!(
            "{} | output {}x{}@{}",
            monitor.connector, monitor.width, monitor.height, monitor.refresh
        );
        draw_line(
            lease_header + 1 + (index - lease_top) as i32,
            &label,
            lease_selected && index + logical_count == selected,
            lines,
            columns,
        );
    }
    if settings.lease_monitors.is_empty() {
        draw_line(
            lease_header + 1,
            "(none - l to add from detected monitors)",
            false,
            lines,
            columns,
        );
    }
}

#[allow(unused_must_use)]
fn draw_captures(
    settings: &Settings,
    processes: &[CaptureProcess],
    selected: usize,
    top: usize,
    lines: i32,
    columns: i32,
) {
    mvaddstr(
        4,
        0,
        "Capture processes (one v4l2-clean-output process per entry)",
    );
    let visible = (lines - 10).max(0) as usize;
    for index in top..settings.leases.len().min(top + visible) {
        let lease = &settings.leases[index];
        let target = settings
            .lease_monitors
            .iter()
            .find(|monitor| monitor.connector == lease.target_monitor);
        let target_name = target.map_or_else(
            || "(no monitor assigned)".into(),
            |monitor| {
                format!(
                    "{} {}x{}@{}",
                    monitor.connector, monitor.width, monitor.height, monitor.refresh
                )
            },
        );
        let process = processes.iter().find(|process| process.index == index);
        let state = process.map_or("Not started", |process| process.state.as_str());
        let log = process.map_or("", |process| process.last_output.as_str());
        let mut label = format!(
            "{}. {} <- {} | DRM {} | vsync {} | {}",
            index + 1,
            target_name,
            lease.video,
            lease.connector,
            lease.vsync,
            state
        );
        if !log.is_empty() {
            label.push_str(" | ");
            label.push_str(log);
        }
        draw_line(
            5 + (index - top) as i32,
            &label,
            index == selected,
            lines,
            columns,
        );
    }
    if settings.leases.is_empty() {
        mvaddstr(5, 2, "(none - press a to add a capture process)");
    }
}

#[allow(unused_must_use)]
fn draw_settings(settings: &Settings, selected: usize, lines: i32, columns: i32) {
    mvaddstr(4, 0, "COMMAND PATHS");
    for (index, (name, value)) in [
        ("gdctl executable", &settings.gdctl),
        ("v4l2-clean-output executable", &settings.capture_path),
        ("Default capture vsync", &settings.default_vsync),
    ]
    .iter()
    .enumerate()
    {
        draw_line(
            6 + index as i32,
            &format!("{name}: {value}"),
            index == selected,
            lines,
            columns,
        );
    }
}

#[allow(unused_must_use)]
fn draw_profiles(profiles: &[String], selected: usize, lines: i32, columns: i32) {
    mvaddstr(4, 0, "SAVED PROFILES");
    for (index, profile) in profiles
        .iter()
        .enumerate()
        .take((lines - 10).max(0) as usize)
    {
        draw_line(5 + index as i32, profile, index == selected, lines, columns);
    }
    if profiles.is_empty() {
        mvaddstr(
            5,
            2,
            "(no saved profiles - press 'n' to save current settings)",
        );
    }
}

fn draw(
    page: Page,
    settings: &Settings,
    processes: &[CaptureProcess],
    profiles: &[String],
    selected: usize,
    top: usize,
    status: &str,
) {
    let (lines, columns) = dimensions();
    draw_header(page, settings, status, lines, columns);
    if lines >= 16 && columns >= 70 {
        match page {
            Page::Monitors => draw_monitors(settings, selected, top, lines, columns),
            Page::Captures => draw_captures(settings, processes, selected, top, lines, columns),
            Page::Settings => draw_settings(settings, selected, lines, columns),
            Page::Profiles => draw_profiles(profiles, selected, lines, columns),
        }
    }
    refresh();
}

fn prompt_text(prompt: &str) -> Option<String> {
    let (lines, columns) = dimensions();
    curs_set(CURSOR_VISIBILITY::CURSOR_VISIBLE);
    mv(lines - 2, 0);
    clrtoeol();
    let _ = mvaddnstr(lines - 2, 0, prompt, columns - 1);
    refresh();
    timeout(-1);
    let mut value = String::new();
    loop {
        let key = getch();
        match key {
            10 | KEY_ENTER => break,
            27 => {
                timeout(200);
                curs_set(CURSOR_VISIBILITY::CURSOR_INVISIBLE);
                return None;
            }
            KEY_BACKSPACE | 127 | 8 => {
                value.pop();
                mv(
                    lines - 2,
                    prompt.chars().count() as i32 + value.chars().count() as i32,
                );
                addch(' ' as u32);
                mv(
                    lines - 2,
                    prompt.chars().count() as i32 + value.chars().count() as i32,
                );
            }
            ch if (32..=126).contains(&ch) && value.len() < 500 => {
                value.push(char::from_u32(ch as u32)?);
                addch(ch as u32);
            }
            _ => {}
        }
        refresh();
    }
    timeout(200);
    curs_set(CURSOR_VISIBILITY::CURSOR_INVISIBLE);
    if value.is_empty() {
        None
    } else {
        Some(value)
    }
}

#[allow(unused_must_use)]
fn choose_from<T>(title: &str, values: &[T], render: impl Fn(&T) -> String) -> Option<usize> {
    if values.is_empty() {
        return None;
    }
    let mut selected = 0usize;
    loop {
        erase();
        let (lines, columns) = dimensions();
        let _ = mvaddnstr(0, 0, title, columns - 1);
        mvaddstr(1, 0, "Enter: choose   Up/Down: select   Esc: cancel");
        let visible = (lines - 6).max(1) as usize;
        let top = selected.saturating_sub(visible - 1);
        for (index, value) in values.iter().enumerate().skip(top).take(visible) {
            let row = render(value);
            if selected == index {
                attron(A_REVERSE);
            }
            let _ = mvaddnstr(3 + (index - top) as i32, 2, &row, columns - 4);
            if selected == index {
                attroff(A_REVERSE);
            }
        }
        refresh();
        match getch() {
            KEY_UP => {
                selected = if selected == 0 {
                    values.len() - 1
                } else {
                    selected - 1
                }
            }
            KEY_DOWN => selected = (selected + 1) % values.len(),
            10 | KEY_ENTER => return Some(selected),
            27 | 113 => return None,
            _ => {}
        }
    }
}

fn choose_monitor(
    detected: &[DetectedMonitor],
    excluded: &HashSet<String>,
    title: &str,
) -> Option<String> {
    let choices: Vec<_> = detected
        .iter()
        .filter(|monitor| !excluded.contains(&monitor.connector))
        .collect();
    if let Some(index) = choose_from(title, &choices, |monitor| {
        format!(
            "{} | {} | {}",
            monitor.connector, monitor.mode, monitor.description
        )
    }) {
        return Some(choices[index].connector.clone());
    }
    if choices.is_empty() && detected.is_empty() {
        return prompt_text("Monitor connector: ");
    }
    None
}

fn choose_mode(monitor: &DetectedMonitor, current: &str) -> Option<String> {
    let mut choices = monitor.modes.clone();
    if !choices.iter().any(|mode| mode == current) && !current.is_empty() {
        choices.push(current.into());
    }
    choices.push("Custom mode...".into());
    let index = choose_from(
        &format!("Modes for {}", monitor.connector),
        &choices,
        Clone::clone,
    )?;
    if choices[index] == "Custom mode..." {
        prompt_text("Custom mode (WIDTHxHEIGHT@HZ): ")
    } else {
        Some(choices[index].clone())
    }
}

fn default_lease_monitor(connector: &str, detected: &[DetectedMonitor]) -> LeaseMonitor {
    let mut lease = LeaseMonitor {
        connector: connector.into(),
        width: "1920".into(),
        height: "1080".into(),
        refresh: "60".into(),
    };
    let Some(mode) = detected
        .iter()
        .find(|monitor| monitor.connector == connector)
        .map(|monitor| monitor.mode.as_str())
    else {
        return lease;
    };
    let Some((resolution, rate)) = mode.split_once('@') else {
        return lease;
    };
    let Some((width, height)) = resolution.split_once('x') else {
        return lease;
    };
    if width.parse::<u32>().is_ok_and(|number| number > 0)
        && height.parse::<u32>().is_ok_and(|number| number > 0)
    {
        lease.width = width.into();
        lease.height = height.into();
    }
    if let Ok(rate) = rate.parse::<f64>() {
        if (1.0..=1000.0).contains(&rate) {
            lease.refresh = ((rate + 0.5) as u32).to_string();
        }
    }
    lease
}

fn add_monitor(settings: &mut Settings, status: &mut String) {
    let excluded: HashSet<_> = settings
        .lease_monitors
        .iter()
        .map(|monitor| monitor.connector.clone())
        .chain(
            settings
                .monitors
                .iter()
                .map(|monitor| monitor.connector.clone()),
        )
        .collect();
    let Some(connector) = choose_monitor(
        &settings.detected_monitors,
        &excluded,
        "Add logical monitor",
    ) else {
        *status = "No unassigned detected monitor selected.".into();
        return;
    };
    let next_x = settings
        .monitors
        .iter()
        .filter_map(|monitor| {
            let x = monitor.x.parse::<i32>().ok()?;
            let width = monitor.mode.split('x').next()?.parse::<i32>().ok()?;
            Some(x + width)
        })
        .max()
        .unwrap_or(0);
    let mode = settings
        .detected_monitors
        .iter()
        .find(|monitor| monitor.connector == connector)
        .map(|monitor| monitor.mode.clone())
        .filter(|mode| !mode.is_empty())
        .unwrap_or_else(|| "1920x1080@60".into());
    settings.monitors.push(LogicalMonitor {
        connector,
        mode,
        primary: if settings.monitors.is_empty() {
            "Yes"
        } else {
            "No"
        }
        .into(),
        scale: "1".into(),
        transform: "normal".into(),
        x: next_x.to_string(),
        y: "0".into(),
    });
    status.clear();
}

fn add_lease_monitor(settings: &mut Settings, status: &mut String) {
    let excluded: HashSet<_> = settings
        .lease_monitors
        .iter()
        .map(|monitor| monitor.connector.clone())
        .chain(
            settings
                .monitors
                .iter()
                .map(|monitor| monitor.connector.clone()),
        )
        .collect();
    let Some(connector) = choose_monitor(
        &settings.detected_monitors,
        &excluded,
        "Add monitor for lease",
    ) else {
        *status = "No unassigned detected monitor selected.".into();
        return;
    };
    settings.lease_monitors.push(default_lease_monitor(
        &connector,
        &settings.detected_monitors,
    ));
    if let Some(lease) = settings
        .leases
        .iter_mut()
        .find(|lease| lease.target_monitor.is_empty())
    {
        lease.target_monitor = connector;
    }
    status.clear();
}

fn next_video(settings: &Settings) -> String {
    (0..1000)
        .map(|suffix| format!("/dev/video{suffix}"))
        .find(|name| !settings.leases.iter().any(|lease| lease.video == *name))
        .unwrap_or_else(|| "/dev/video-new".into())
}

fn next_connector(settings: &Settings) -> String {
    (466..100000)
        .map(|suffix| format!("connector:{suffix}"))
        .find(|name| !settings.leases.iter().any(|lease| lease.connector == *name))
        .unwrap_or_else(|| "connector:new".into())
}

fn add_capture(settings: &mut Settings) {
    let target = settings
        .lease_monitors
        .iter()
        .find(|monitor| {
            !settings
                .leases
                .iter()
                .any(|lease| lease.target_monitor == monitor.connector)
        })
        .map_or_else(String::new, |monitor| monitor.connector.clone());
    let video = next_video(settings);
    let connector = next_connector(settings);
    let vsync = settings.default_vsync.clone();
    settings.leases.push(CaptureLease {
        target_monitor: target,
        video,
        connector,
        vsync,
    });
}

fn edit_value(name: &str, value: &mut String) {
    let prompt = format!("{name} [{}]: ", value);
    if let Some(input) = prompt_text(&prompt) {
        *value = input;
    }
}

#[allow(unused_must_use)]
fn edit_monitor(monitor: &mut LogicalMonitor, detected: &[DetectedMonitor]) {
    let fields = [
        "Monitor connector",
        "Mode",
        "Primary (Yes/No)",
        "Scale",
        "Transform",
        "X position",
        "Y position",
    ];
    let mut selected = 0;
    loop {
        erase();
        let (lines, columns) = dimensions();
        mvaddstr(
            0,
            0,
            "Logical monitor - Enter/e edit, Space toggle, Esc back",
        );
        let values = [
            &monitor.connector,
            &monitor.mode,
            &monitor.primary,
            &monitor.scale,
            &monitor.transform,
            &monitor.x,
            &monitor.y,
        ];
        for index in 0..fields.len() {
            let row = format!("{}: {}", fields[index], values[index]);
            if selected == index {
                attron(A_REVERSE);
            }
            let _ = mvaddnstr(2 + index as i32, 2, &row, columns - 4);
            if selected == index {
                attroff(A_REVERSE);
            }
        }
        refresh();
        match getch() {
            KEY_UP => {
                selected = if selected == 0 {
                    fields.len() - 1
                } else {
                    selected - 1
                }
            }
            KEY_DOWN => selected = (selected + 1) % fields.len(),
            10 | KEY_ENTER | 101 => match selected {
                0 => edit_value(fields[selected], &mut monitor.connector),
                1 => {
                    let available = detected
                        .iter()
                        .find(|item| item.connector == monitor.connector);
                    if let Some(item) = available {
                        if let Some(mode) = choose_mode(item, &monitor.mode) {
                            monitor.mode = mode;
                        }
                    } else {
                        edit_value(fields[selected], &mut monitor.mode);
                    }
                }
                2 => {
                    monitor.primary = if monitor.primary == "Yes" {
                        "No"
                    } else {
                        "Yes"
                    }
                    .into()
                }
                3 => edit_value(fields[selected], &mut monitor.scale),
                4 => edit_value(fields[selected], &mut monitor.transform),
                5 => edit_value(fields[selected], &mut monitor.x),
                _ => edit_value(fields[selected], &mut monitor.y),
            },
            32 if selected == 2 => {
                monitor.primary = if monitor.primary == "Yes" {
                    "No"
                } else {
                    "Yes"
                }
                .into()
            }
            27 | 113 => break,
            _ => {}
        }
        let _ = lines;
    }
}

#[allow(unused_must_use)]
fn edit_lease_monitor(monitor: &mut LeaseMonitor, detected: &[DetectedMonitor]) {
    let fields = [
        "Monitor connector",
        "Output width",
        "Output height",
        "Output refresh (Hz)",
    ];
    let mut selected = 0;
    loop {
        erase();
        let (_, columns) = dimensions();
        mvaddstr(0, 0, "Lease monitor - Enter/e edit, Esc back");
        let values = [
            &monitor.connector,
            &monitor.width,
            &monitor.height,
            &monitor.refresh,
        ];
        for index in 0..fields.len() {
            let row = format!("{}: {}", fields[index], values[index]);
            if selected == index {
                attron(A_REVERSE);
            }
            let _ = mvaddnstr(2 + index as i32, 2, &row, columns - 4);
            if selected == index {
                attroff(A_REVERSE);
            }
        }
        refresh();
        match getch() {
            KEY_UP => {
                selected = if selected == 0 {
                    fields.len() - 1
                } else {
                    selected - 1
                }
            }
            KEY_DOWN => selected = (selected + 1) % fields.len(),
            10 | KEY_ENTER | 101 => {
                match selected {
                    0 => edit_value(fields[0], &mut monitor.connector),
                    1 => edit_value(fields[1], &mut monitor.width),
                    2 => edit_value(fields[2], &mut monitor.height),
                    _ => edit_value(fields[3], &mut monitor.refresh),
                }
                if selected == 0 {
                    let defaults = default_lease_monitor(&monitor.connector, detected);
                    monitor.width = defaults.width;
                    monitor.height = defaults.height;
                    monitor.refresh = defaults.refresh;
                }
            }
            27 | 113 => break,
            _ => {}
        }
    }
}

#[allow(unused_must_use)]
fn edit_capture(lease: &mut CaptureLease, settings: &Settings, index: usize) {
    let fields = [
        "Lease monitor output",
        "V4L2 video device",
        "DRM connector ID/name",
        "Vsync (On/Off)",
    ];
    let mut selected = 0;
    loop {
        erase();
        let (_, columns) = dimensions();
        mvaddstr(
            0,
            0,
            "Capture input and target - Enter/e edit, Space toggle, Esc back",
        );
        let values = [
            &lease.target_monitor,
            &lease.video,
            &lease.connector,
            &lease.vsync,
        ];
        for field in 0..fields.len() {
            let row = format!("{}: {}", fields[field], values[field]);
            if selected == field {
                attron(A_REVERSE);
            }
            let _ = mvaddnstr(2 + field as i32, 2, &row, columns - 4);
            if selected == field {
                attroff(A_REVERSE);
            }
        }
        refresh();
        match getch() {
            KEY_UP => {
                selected = if selected == 0 {
                    fields.len() - 1
                } else {
                    selected - 1
                }
            }
            KEY_DOWN => selected = (selected + 1) % fields.len(),
            10 | KEY_ENTER | 101 => match selected {
                0 => {
                    let excluded: HashSet<String> = settings
                        .leases
                        .iter()
                        .enumerate()
                        .filter(|(candidate, lease)| {
                            *candidate != index && !lease.target_monitor.is_empty()
                        })
                        .map(|(_, lease)| lease.target_monitor.clone())
                        .collect();
                    let choices: Vec<_> = settings
                        .lease_monitors
                        .iter()
                        .filter(|monitor| !excluded.contains(&monitor.connector))
                        .collect();
                    if let Some(choice) = choose_from("Lease monitor output", &choices, |item| {
                        format!(
                            "{} | {}x{}@{}",
                            item.connector, item.width, item.height, item.refresh
                        )
                    }) {
                        lease.target_monitor = choices[choice].connector.clone();
                    }
                }
                1 => edit_value(fields[1], &mut lease.video),
                2 => edit_value(fields[2], &mut lease.connector),
                _ => lease.vsync = if lease.vsync == "On" { "Off" } else { "On" }.into(),
            },
            32 if selected == 3 => {
                lease.vsync = if lease.vsync == "On" { "Off" } else { "On" }.into()
            }
            27 | 113 => break,
            _ => {}
        }
    }
}

fn edit_settings(settings: &mut Settings, selected: usize) {
    match selected {
        0 => edit_value("gdctl executable", &mut settings.gdctl),
        1 => edit_value("v4l2-clean-output executable", &mut settings.capture_path),
        2 => {
            settings.default_vsync = if settings.default_vsync == "On" {
                "Off"
            } else {
                "On"
            }
            .into()
        }
        _ => {}
    }
}

fn list_profiles() -> Vec<String> {
    let Ok(entries) = fs::read_dir(profile_directory()) else {
        return Vec::new();
    };
    let mut profiles: Vec<_> = entries
        .flatten()
        .filter_map(|entry| {
            let path = entry.path();
            if entry.file_type().ok()?.is_file() && path.extension()? == "json" {
                path.file_stem()
                    .map(|stem| stem.to_string_lossy().into_owned())
            } else {
                None
            }
        })
        .collect();
    profiles.sort();
    profiles
}

fn save_profile(settings: &Settings, name: &str) -> Result<(), String> {
    let path = profile_path(name)?;
    fs::create_dir_all(profile_directory())
        .map_err(|error| format!("Failed to create profile directory: {error}"))?;
    let json = serde_json::to_string_pretty(settings)
        .map_err(|error| format!("Failed to serialize profile: {error}"))?;
    fs::write(&path, json).map_err(|error| format!("Failed to save profile: {error}"))
}

fn load_profile(settings: &mut Settings, name: &str) -> Result<(), String> {
    let path = profile_path(name)?;
    let contents = fs::read_to_string(&path)
        .map_err(|error| format!("Failed to load profile {}: {error}", path.display()))?;
    *settings = serde_json::from_str(&contents)
        .map_err(|error| format!("Failed to parse profile {}: {error}", path.display()))?;
    Ok(())
}

fn delete_profile(name: &str) -> Result<(), String> {
    let path = profile_path(name)?;
    fs::remove_file(&path)
        .map_err(|error| format!("Failed to delete profile {}: {error}", path.display()))
}

fn run_command(args: &[String]) -> Result<(), String> {
    def_prog_mode();
    endwin();
    println!("\nRunning:");
    for arg in args {
        print!(" {:?} ", arg);
    }
    println!("\n");
    let status = Command::new(&args[0])
        .args(&args[1..])
        .status()
        .map_err(|error| format!("Unable to start {}: {error}", args[0]))?;
    println!("\nCommand finished with {status}.");
    println!("Press Enter to return to the TUI.");
    let mut input = String::new();
    let _ = io::stdin().read_line(&mut input);
    reset_prog_mode();
    clear();
    refresh();
    if status.success() {
        Ok(())
    } else {
        Err(format!("{} exited with {status}.", args[0]))
    }
}

fn read_child_output(mut reader: impl Read + Send + 'static, sender: mpsc::Sender<String>) {
    thread::spawn(move || {
        let mut contents = String::new();
        let mut buffer = [0; 1024];
        loop {
            match reader.read(&mut buffer) {
                Ok(0) | Err(_) => break,
                Ok(count) => {
                    contents.push_str(&String::from_utf8_lossy(&buffer[..count]));
                    while let Some(end) = contents.find('\n') {
                        let line = contents[..end].trim().to_owned();
                        contents.drain(..=end);
                        let _ = sender.send(line);
                    }
                    if contents.len() > 1024 {
                        contents = contents[contents.len() - 1024..].to_owned();
                    }
                }
            }
        }
        if !contents.trim().is_empty() {
            let _ = sender.send(contents.trim().to_owned());
        }
    });
}

fn start_captures(settings: &Settings, processes: &mut Vec<CaptureProcess>) -> Result<(), String> {
    stop_captures(processes);
    for (index, lease) in settings.leases.iter().enumerate() {
        let args = capture_arguments(settings, lease).ok_or_else(|| {
            "A capture target must be selected from the lease monitors.".to_owned()
        })?;
        let mut child = Command::new(&args[0])
            .args(&args[1..])
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn()
            .map_err(|error| format!("Unable to start capture process: {error}"))?;
        let (sender, receiver) = mpsc::channel();
        if let Some(stdout) = child.stdout.take() {
            read_child_output(stdout, sender.clone());
        }
        if let Some(stderr) = child.stderr.take() {
            read_child_output(stderr, sender);
        }
        processes.push(CaptureProcess {
            index,
            child,
            output: receiver,
            state: "Running".into(),
            last_output: String::new(),
        });
    }
    Ok(())
}

fn update_processes(processes: &mut [CaptureProcess]) {
    for process in processes {
        while let Ok(output) = process.output.try_recv() {
            process.last_output = output;
        }
        if process.state != "Running" {
            continue;
        }
        match process.child.try_wait() {
            Ok(Some(status)) => {
                process.state = if let Some(code) = status.code() {
                    format!("Exit {code}")
                } else {
                    "Stopped".into()
                }
            }
            Err(_) => process.state = "Wait error".into(),
            Ok(None) => {}
        }
    }
}

fn any_running(processes: &[CaptureProcess]) -> bool {
    processes.iter().any(|process| process.state == "Running")
}

fn stop_captures(processes: &mut [CaptureProcess]) {
    for process in processes
        .iter_mut()
        .filter(|process| process.state == "Running")
    {
        unsafe {
            libc::kill(process.child.id() as libc::pid_t, libc::SIGINT);
        }
    }
    let deadline = Instant::now() + Duration::from_secs(3);
    while Instant::now() < deadline && any_running(processes) {
        update_processes(processes);
        thread::sleep(Duration::from_millis(100));
    }
    for process in processes
        .iter_mut()
        .filter(|process| process.state == "Running")
    {
        unsafe {
            libc::kill(process.child.id() as libc::pid_t, libc::SIGTERM);
        }
        let _ = process.child.wait();
        process.state = "Stopped".into();
    }
    update_processes(processes);
}

fn existing_profiles() -> Vec<String> {
    list_profiles()
}

fn selected_count(page: Page, settings: &Settings, profiles: &[String]) -> usize {
    match page {
        Page::Monitors => settings.monitors.len() + settings.lease_monitors.len(),
        Page::Captures => settings.leases.len(),
        Page::Settings => 3,
        Page::Profiles => profiles.len(),
    }
}

fn handle_key(
    key: i32,
    page: &mut Page,
    settings: &mut Settings,
    processes: &mut Vec<CaptureProcess>,
    selected: &mut usize,
    top: &mut usize,
    status: &mut String,
) -> bool {
    let profiles = existing_profiles();
    let logical_count = settings.monitors.len();
    let monitor_count = logical_count + settings.lease_monitors.len();
    let count = selected_count(*page, settings, &profiles);
    match key {
        ERR => {}
        KEY_UP if count > 0 => {
            *selected = if *selected == 0 {
                count - 1
            } else {
                *selected - 1
            }
        }
        KEY_DOWN if count > 0 => *selected = (*selected + 1) % count,
        9 => {
            *page = page.next();
            *selected = 0;
            *top = 0;
        }
        117 if *page == Page::Monitors => {
            *status = match refresh_monitors(settings, false) {
                Ok(status) => status,
                Err(error) => error,
            };
        }
        109 if *page == Page::Monitors && !any_running(processes) => {
            let previous = settings.monitors.len();
            add_monitor(settings, status);
            if settings.monitors.len() != previous {
                *selected = settings.monitors.len() - 1;
            }
            *top = 0;
        }
        108 if *page == Page::Monitors && !any_running(processes) => {
            if *selected < logical_count {
                let connector = settings.monitors.remove(*selected).connector;
                settings.lease_monitors.push(default_lease_monitor(
                    &connector,
                    &settings.detected_monitors,
                ));
                if let Some(lease) = settings
                    .leases
                    .iter_mut()
                    .find(|lease| lease.target_monitor.is_empty())
                {
                    lease.target_monitor = connector.clone();
                }
                *selected = settings.monitors.len() + settings.lease_monitors.len() - 1;
                *status = format!("Moved {connector} to leased monitors.");
            } else {
                let previous = settings.lease_monitors.len();
                add_lease_monitor(settings, status);
                if settings.lease_monitors.len() != previous {
                    *selected = settings.monitors.len() + settings.lease_monitors.len() - 1;
                }
            }
            *top = 0;
        }
        97 if *page == Page::Captures && !any_running(processes) => {
            add_capture(settings);
            *selected = settings.leases.len() - 1;
            status.clear();
        }
        110 if *page == Page::Profiles && !any_running(processes) => {
            if let Some(name) = prompt_text("Profile name to save: ") {
                match save_profile(settings, &name) {
                    Ok(()) => {
                        *status = format!("Profile '{name}' saved.");
                        *selected = existing_profiles().len().saturating_sub(1);
                    }
                    Err(error) => *status = error,
                }
            }
        }
        111 | 10 | KEY_ENTER if *page == Page::Profiles && !any_running(processes) => {
            if let Some(name) = profiles.get(*selected) {
                match load_profile(settings, name) {
                    Ok(()) => {
                        *status = format!("Profile '{name}' loaded.");
                        if let Ok(refresh) = refresh_monitors(settings, false) {
                            status.push_str(&format!(" {refresh}"));
                        }
                    }
                    Err(error) => *status = error,
                }
                *selected = 0;
            }
        }
        120 if *page == Page::Profiles && !any_running(processes) => {
            if let Some(name) = profiles.get(*selected) {
                let confirmation = format!("Delete '{name}'? (y/N): ");
                if prompt_text(&confirmation).is_some_and(|answer| answer == "y" || answer == "Y") {
                    match delete_profile(name) {
                        Ok(()) => {
                            *status = format!("Profile '{name}' deleted.");
                            *selected =
                                (*selected).min(existing_profiles().len().saturating_sub(1));
                        }
                        Err(error) => *status = error,
                    }
                }
            }
        }
        101 | 10 | KEY_ENTER => {
            if any_running(processes) {
                *status = "Stop captures before editing configuration.".into();
            } else {
                match *page {
                    Page::Settings => {
                        let old_gdctl = settings.gdctl.clone();
                        edit_settings(settings, *selected);
                        if old_gdctl != settings.gdctl {
                            *status = match refresh_monitors(settings, false) {
                                Ok(status) => status,
                                Err(error) => error,
                            }
                        }
                    }
                    Page::Monitors if *selected < logical_count => {
                        edit_monitor(
                            &mut settings.monitors[*selected],
                            &settings.detected_monitors,
                        );
                    }
                    Page::Monitors if *selected < monitor_count => {
                        let index = *selected - logical_count;
                        let previous = settings.lease_monitors[index].connector.clone();
                        edit_lease_monitor(
                            &mut settings.lease_monitors[index],
                            &settings.detected_monitors,
                        );
                        let changed = settings.lease_monitors[index].connector != previous;
                        if changed {
                            let edited = settings.lease_monitors[index].connector.clone();
                            for lease in &mut settings.leases {
                                if lease.target_monitor == previous {
                                    lease.target_monitor = edited.clone();
                                }
                            }
                        }
                    }
                    Page::Captures if *selected < settings.leases.len() => {
                        let settings_snapshot = settings.clone();
                        edit_capture(
                            &mut settings.leases[*selected],
                            &settings_snapshot,
                            *selected,
                        );
                    }
                    _ => {}
                }
            }
        }
        100 => {
            if any_running(processes) {
                *status = "Stop captures before removing a monitor or input.".into();
            } else {
                match *page {
                    Page::Monitors if *selected < logical_count => {
                        settings.monitors.remove(*selected);
                        status.clear();
                    }
                    Page::Monitors if *selected < monitor_count => {
                        let index = *selected - logical_count;
                        let removed = settings.lease_monitors.remove(index).connector;
                        for lease in &mut settings.leases {
                            if lease.target_monitor == removed {
                                lease.target_monitor.clear();
                            }
                        }
                        status.clear();
                    }
                    Page::Captures if *selected < settings.leases.len() => {
                        settings.leases.remove(*selected);
                        status.clear();
                    }
                    Page::Settings => *status = "Global settings cannot be removed.".into(),
                    _ => {}
                }
            }
            *top = 0;
        }
        103 if *page == Page::Monitors => {
            if any_running(processes) {
                *status = "Stop captures before applying a new monitor layout.".into();
            } else if settings.monitors.is_empty() && settings.lease_monitors.is_empty() {
                *status = "Add at least one logical or lease monitor before applying.".into();
            } else if let Err(error) = validate(settings, false) {
                *status = error;
            } else {
                match run_command(&gdctl_arguments(settings)) {
                    Ok(()) => {
                        let refreshed = refresh_monitors(settings, false).unwrap_or_default();
                        *status = format!("Monitor layout and lease monitors applied. {refreshed}");
                    }
                    Err(error) => *status = error,
                }
            }
        }
        114 if *page == Page::Captures => {
            if any_running(processes) {
                *status = "Capture processes are already running.".into();
            } else if settings.leases.is_empty() {
                *status = "Add at least one capture input first.".into();
            } else if let Err(error) = validate(settings, true) {
                *status = error;
            } else {
                match start_captures(settings, processes) {
                    Ok(()) => {
                        *selected = 0;
                        *top = 0;
                        *status = "Started one capture process per input.".into();
                    }
                    Err(error) => {
                        stop_captures(processes);
                        *status = error;
                    }
                }
            }
        }
        115 if any_running(processes) => {
            stop_captures(processes);
            *status = "Stopped all capture processes.".into();
        }
        113 | 81 => {
            stop_captures(processes);
            return true;
        }
        _ => {}
    }
    false
}

fn run() -> Result<(), String> {
    if !nix::isatty() {
        return Err("v4l2-clean-output-tui requires an interactive terminal.".into());
    }
    unsafe {
        libc::signal(
            libc::SIGINT,
            handle_interrupt as *const () as libc::sighandler_t,
        );
    }
    let mut settings = Settings::default();
    let mut processes = Vec::new();
    let mut page = Page::Monitors;
    let mut selected = 0usize;
    let mut top = 0usize;
    let mut status = match refresh_monitors(&mut settings, true) {
        Ok(status) => status,
        Err(error) => error,
    };

    initscr();
    cbreak();
    noecho();
    keypad(stdscr(), true);
    curs_set(CURSOR_VISIBILITY::CURSOR_INVISIBLE);
    timeout(200);

    loop {
        update_processes(&mut processes);
        if INTERRUPTED.swap(false, Ordering::Relaxed) {
            if any_running(&processes) {
                stop_captures(&mut processes);
                status = "Interrupted; stopped all capture processes.".into();
            } else {
                break;
            }
        }
        let profiles = existing_profiles();
        let count = selected_count(page, &settings, &profiles);
        selected = if count == 0 {
            0
        } else {
            selected.min(count - 1)
        };
        let (lines, _) = dimensions();
        let visible = if page == Page::Monitors {
            let logical = settings.monitors.len();
            let logical_visible = ((lines - 12) / 2).max(1) as usize;
            let lease_visible = ((lines - 12).max(1) as usize).saturating_sub(logical_visible);
            if selected >= logical {
                selected = logical
                    + (selected - logical).min(settings.lease_monitors.len().saturating_sub(1));
                lease_visible.max(1)
            } else {
                logical_visible
            }
        } else {
            (lines - 10).max(1) as usize
        };
        let selected_in_list = if page == Page::Monitors && selected >= settings.monitors.len() {
            selected - settings.monitors.len()
        } else {
            selected
        };
        if selected_in_list < top {
            top = selected_in_list;
        } else if selected_in_list >= top + visible {
            top = selected_in_list - visible + 1;
        }
        draw(
            page, &settings, &processes, &profiles, selected, top, &status,
        );
        let key = getch();
        if handle_key(
            key,
            &mut page,
            &mut settings,
            &mut processes,
            &mut selected,
            &mut top,
            &mut status,
        ) {
            break;
        }
    }
    stop_captures(&mut processes);
    endwin();
    Ok(())
}

mod nix {
    pub fn isatty() -> bool {
        unsafe { libc::isatty(libc::STDIN_FILENO) == 1 && libc::isatty(libc::STDOUT_FILENO) == 1 }
    }
}

fn main() {
    if let Err(error) = run() {
        endwin();
        eprintln!("{error}");
        std::process::exit(2);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_unique_display_modes() {
        assert_eq!(
            parse_modes("Current mode: 1920x1080@60.00Hz; fallback 1280x720@59.9"),
            ["1920x1080@60.00", "1280x720@59.9"]
        );
    }

    #[test]
    fn parses_a_single_monitor_logical_layout() {
        let output = "\
Monitor HDMI-A-1 (Display)
  Modes: 1920x1080@60.00
  Current mode:
    1920x1080@60.00
Logical monitors:
  Logical monitor #1:
    Position: (0, 0)
    Scale: 1
    Transform: normal
    Primary: yes
    Monitors: (1)
      HDMI-A-1 (Display)
";
        let mut logical = Vec::new();
        let (detected, supported) = parse_detected_monitors(output, &mut logical);
        assert!(supported);
        assert_eq!(detected.len(), 1);
        assert_eq!(logical[0].connector, "HDMI-A-1");
        assert_eq!(logical[0].mode, "1920x1080@60.00");
        assert_eq!(logical[0].primary, "Yes");
    }

    #[test]
    fn rejects_mirrored_logical_monitor_groups() {
        let output = "\
Monitor HDMI-A-1 (Display)
  1920x1080@60.00
Logical monitors:
  Logical monitor #1:
    Monitors: (2)
      HDMI-A-1 (Display)
";
        let mut logical = Vec::new();
        let (_, supported) = parse_detected_monitors(output, &mut logical);
        assert!(!supported);
    }

    #[test]
    fn validates_monitor_exclusivity_and_unique_capture_targets() {
        let mut settings = Settings::default();
        settings.lease_monitors.push(LeaseMonitor {
            connector: "HDMI-A-1".into(),
            width: "1920".into(),
            height: "1080".into(),
            refresh: "60".into(),
        });
        settings.leases[0].target_monitor = "HDMI-A-1".into();
        assert!(validate(&settings, true).is_ok());
        settings.leases.push(settings.leases[0].clone());
        assert!(validate(&settings, true).is_err());
    }

    #[test]
    fn profile_names_cannot_escape_profile_directory() {
        assert!(profile_path("../other").is_err());
        assert!(profile_path("studio-1").is_ok());
    }
}
