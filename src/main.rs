mod capture;
mod display;

use std::env;
use std::process::ExitCode;
use std::sync::atomic::{AtomicBool, Ordering};
use v4l::Device;

static RUNNING: AtomicBool = AtomicBool::new(true);

extern "C" fn handle_signal(_: libc::c_int) {
    RUNNING.store(false, Ordering::Relaxed);
}

struct Options {
    video: Option<String>,
    connector: String,
    width: u32,
    height: u32,
    refresh_hz: u32,
    vsync: bool,
    list_connectors: bool,
}

impl Default for Options {
    fn default() -> Self {
        Self {
            video: None,
            connector: "auto".into(),
            width: 0,
            height: 0,
            refresh_hz: 0,
            vsync: true,
            list_connectors: false,
        }
    }
}

fn usage(program: &str) -> String {
    format!(
        "Usage: {program} --video /dev/video0 [options]\n\
         \x20      {program} --list-connectors\n\n\
         Options:\n\
         \x20 --video PATH       V4L2 capture device (single-planar streaming)\n\
         \x20 --connector NAME   DRM connector name or ID (default: auto)\n\
         \x20 --width PIXELS     Output width (default: connector preferred mode)\n\
         \x20 --height PIXELS    Output height (default: connector preferred mode)\n\
         \x20 --refresh HZ       Output refresh rate (default: preferred rate)\n\
         \x20 --vsync on|off     Wait for page flip/vblank (default: on)\n\
         \x20 --no-vsync         Alias for --vsync off\n\
         \x20 --list-connectors  List connectors offered for DRM leasing and exit\n\
         \x20 --help             Show this help"
    )
}

fn parse_unsigned(argument: &str, value_name: &str) -> Result<u32, String> {
    argument
        .parse::<u32>()
        .map_err(|_| format!("Invalid output {value_name}."))
}

fn parse_options(arguments: impl Iterator<Item = String>) -> Result<Option<Options>, String> {
    let mut args = arguments.peekable();
    let program = env::args()
        .next()
        .unwrap_or_else(|| "v4l2-clean-output".into());
    let mut options = Options::default();
    while let Some(argument) = args.next() {
        match argument.as_str() {
            "--help" | "-h" => {
                println!("{}", usage(&program));
                return Ok(None);
            }
            "--list-connectors" => options.list_connectors = true,
            "--no-vsync" => options.vsync = false,
            "--video" | "--connector" | "--width" | "--height" | "--refresh" | "--vsync" => {
                let value = args
                    .next()
                    .ok_or_else(|| format!("Missing value for {argument}."))?;
                match argument.as_str() {
                    "--video" => options.video = Some(value),
                    "--connector" => options.connector = value,
                    "--width" => options.width = parse_unsigned(&value, "width")?,
                    "--height" => options.height = parse_unsigned(&value, "height")?,
                    "--refresh" => options.refresh_hz = parse_unsigned(&value, "refresh rate")?,
                    "--vsync" if value == "on" => options.vsync = true,
                    "--vsync" if value == "off" => options.vsync = false,
                    _ => return Err("--vsync must be on or off.".into()),
                }
            }
            _ => return Err(format!("Unknown option: {argument}.")),
        }
    }
    if !options.list_connectors && options.video.as_deref().unwrap_or_default().is_empty() {
        return Err("--video is required unless --list-connectors is used.".into());
    }
    if (options.width == 0) != (options.height == 0) {
        return Err("--width and --height must be specified together.".into());
    }
    Ok(Some(options))
}

fn run() -> Result<(), String> {
    let options = match parse_options(env::args().skip(1))? {
        Some(options) => options,
        None => return Ok(()),
    };
    let connectors = display::DrmOutput::enumerate()?;
    if options.list_connectors {
        for connector in connectors {
            println!("{}\t{}", connector.id, connector.name);
        }
        return Ok(());
    }
    if connectors.is_empty() {
        return Err("The compositor did not offer any DRM lease connectors.".into());
    }

    let video = options.video.as_deref().expect("validated video option");
    let device =
        Device::with_path(video).map_err(|error| format!("Cannot open {video}: {error}"))?;
    let mut capture = capture::Capture::open(&device).map_err(|error| error.to_string())?;
    let mut output = display::DrmOutput::open(
        &options.connector,
        options.width,
        options.height,
        options.refresh_hz,
    )?;
    println!(
        "Capturing {}x{} from {} to {} at {}x{}@{} Hz; vsync {}. Press Ctrl+C to stop.",
        capture.width(),
        capture.height(),
        video,
        output.name(),
        output.width(),
        output.height(),
        output.refresh_hz(),
        if options.vsync { "on" } else { "off" }
    );

    unsafe {
        libc::signal(
            libc::SIGINT,
            handle_signal as *const () as libc::sighandler_t,
        );
        libc::signal(
            libc::SIGTERM,
            handle_signal as *const () as libc::sighandler_t,
        );
    }
    let mut frame = Vec::new();
    while RUNNING.load(Ordering::Relaxed) {
        if !capture
            .read_frame(&mut frame)
            .map_err(|error| error.to_string())?
        {
            continue;
        }
        if capture.width() != output.width() || capture.height() != output.height() {
            let output_frame = capture::resize_bilinear(
                &frame,
                capture.width(),
                capture.height(),
                output.width(),
                output.height(),
            )
            .map_err(|error| error.to_string())?;
            output.present(&output_frame, options.vsync)?;
        } else {
            output.present(&frame, options.vsync)?;
        }
    }
    Ok(())
}

fn main() -> ExitCode {
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(error) => {
            eprintln!("{error}");
            ExitCode::from(
                if error.starts_with("Unknown option:")
                    || error.starts_with("Missing value")
                    || error.starts_with("Invalid output")
                    || error.starts_with("--")
                    || error.starts_with("--vsync")
                {
                    2
                } else {
                    1
                },
            )
        }
    }
}
