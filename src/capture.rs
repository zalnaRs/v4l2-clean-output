use std::io;
use std::time::Duration;

use v4l::buffer::Type;
use v4l::format::Format;
use v4l::io::mmap::Stream;
use v4l::io::traits::CaptureStream;
use v4l::video::Capture as VideoCapture;
use v4l::Device;

pub struct Capture<'a> {
    stream: Stream<'a>,
    format: Format,
}

impl<'a> Capture<'a> {
    pub fn open(device: &'a Device) -> io::Result<Self> {
        let format = device.format()?;
        if format.width == 0 || format.height == 0 {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "V4L2 device reported an empty video mode.",
            ));
        }
        let mut stream = Stream::with_buffers(device, Type::VideoCapture, 4)?;
        stream.set_timeout(Duration::from_secs(1));
        Ok(Self { stream, format })
    }

    pub fn width(&self) -> u32 {
        self.format.width
    }

    pub fn height(&self) -> u32 {
        self.format.height
    }

    pub fn read_frame(&mut self, bgra: &mut Vec<u8>) -> io::Result<bool> {
        let (data, metadata) = match self.stream.next() {
            Ok(frame) => frame,
            Err(error) if error.kind() == io::ErrorKind::TimedOut => return Ok(false),
            Err(error) => return Err(error),
        };
        let bytes_used = (metadata.bytesused as usize).min(data.len());
        convert_frame(&data[..bytes_used], self.format, bgra)?;
        Ok(true)
    }
}

fn checked_output_size(width: u32, height: u32) -> io::Result<usize> {
    (width as usize)
        .checked_mul(height as usize)
        .and_then(|pixels| pixels.checked_mul(4))
        .ok_or_else(|| {
            io::Error::new(
                io::ErrorKind::InvalidData,
                "V4L2 frame dimensions overflow addressable memory.",
            )
        })
}

fn has_bytes(data: &[u8], offset: usize, needed: usize) -> bool {
    offset <= data.len() && needed <= data.len() - offset
}

fn clamp_color(value: i32) -> u8 {
    value.clamp(0, 255) as u8
}

fn yuv_to_bgra(y_value: u8, u_value: u8, v_value: u8, format: Format, dst: &mut [u8]) {
    let u = i32::from(u_value) - 128;
    let v = i32::from(v_value) - 128;
    let full_range = format.quantization as u32 == 1;
    let rec709 = format.colorspace as u32 == 3;
    let mut y = i32::from(y_value);
    let (red, green, blue) = if full_range {
        if rec709 {
            (
                (256 * y + 403 * v + 128) >> 8,
                (256 * y - 48 * u - 120 * v + 128) >> 8,
                (256 * y + 475 * u + 128) >> 8,
            )
        } else {
            (
                (256 * y + 359 * v + 128) >> 8,
                (256 * y - 88 * u - 183 * v + 128) >> 8,
                (256 * y + 454 * u + 128) >> 8,
            )
        }
    } else {
        y = (y - 16).max(0);
        if rec709 {
            (
                (298 * y + 459 * v + 128) >> 8,
                (298 * y - 55 * u - 136 * v + 128) >> 8,
                (298 * y + 541 * u + 128) >> 8,
            )
        } else {
            (
                (298 * y + 409 * v + 128) >> 8,
                (298 * y - 100 * u - 208 * v + 128) >> 8,
                (298 * y + 516 * u + 128) >> 8,
            )
        }
    };
    dst[..4].copy_from_slice(&[clamp_color(blue), clamp_color(green), clamp_color(red), 255]);
}

fn convert_frame(data: &[u8], format: Format, bgra: &mut Vec<u8>) -> io::Result<()> {
    let width = format.width as usize;
    let height = format.height as usize;
    let output_size = checked_output_size(format.width, format.height)?;
    bgra.resize(output_size, 0);
    let pixel_format = format.fourcc.str().unwrap_or("");

    if pixel_format == "YUYV" || pixel_format == "UYVY" {
        let packed_width = width.div_ceil(2).checked_mul(4).ok_or_else(|| {
            io::Error::new(io::ErrorKind::InvalidData, "Invalid V4L2 frame stride.")
        })?;
        let stride = if format.stride == 0 {
            packed_width
        } else {
            format.stride as usize
        };
        let frame_size = stride.checked_mul(height);
        if stride < packed_width || !frame_size.is_some_and(|size| has_bytes(data, 0, size)) {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "V4L2 YUV 4:2:2 frame is shorter than its reported dimensions.",
            ));
        }
        for y in 0..height {
            let row = &data[y * stride..];
            for x in (0..width).step_by(2) {
                let pair = &row[(x / 2) * 4..];
                let (y0, u, y1, v) = if pixel_format == "YUYV" {
                    (pair[0], pair[1], pair[2], pair[3])
                } else {
                    (pair[1], pair[0], pair[3], pair[2])
                };
                let offset = (y * width + x) * 4;
                yuv_to_bgra(y0, u, v, format, &mut bgra[offset..offset + 4]);
                if x + 1 < width {
                    yuv_to_bgra(y1, u, v, format, &mut bgra[offset + 4..offset + 8]);
                }
            }
        }
        return Ok(());
    }

    if pixel_format == "RGB3" || pixel_format == "BGR3" {
        let packed_width = width.checked_mul(3).ok_or_else(|| {
            io::Error::new(io::ErrorKind::InvalidData, "Invalid V4L2 frame stride.")
        })?;
        let stride = if format.stride == 0 {
            packed_width
        } else {
            format.stride as usize
        };
        let frame_size = stride.checked_mul(height);
        if stride < packed_width || !frame_size.is_some_and(|size| has_bytes(data, 0, size)) {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "V4L2 RGB frame is shorter than its reported dimensions.",
            ));
        }
        for y in 0..height {
            for x in 0..width {
                let src = y * stride + x * 3;
                let dst = (y * width + x) * 4;
                let rgb = &data[src..src + 3];
                let converted = if pixel_format == "RGB3" {
                    [rgb[2], rgb[1], rgb[0], 255]
                } else {
                    [rgb[0], rgb[1], rgb[2], 255]
                };
                bgra[dst..dst + 4].copy_from_slice(&converted);
            }
        }
        return Ok(());
    }

    if pixel_format == "NV12" {
        let stride = if format.stride == 0 {
            width
        } else {
            format.stride as usize
        };
        let y_size = stride.checked_mul(height);
        let chroma_stride = stride;
        let chroma_size = chroma_stride.checked_mul(height.div_ceil(2));
        let frame_size = y_size.zip(chroma_size).and_then(|(y, c)| y.checked_add(c));
        if stride < width || !frame_size.is_some_and(|size| has_bytes(data, 0, size)) {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "V4L2 NV12 frame is shorter than its reported dimensions.",
            ));
        }
        let y_size = y_size.unwrap();
        let chroma_size = chroma_size.unwrap();
        let chroma = &data[y_size..y_size + chroma_size];
        for y in 0..height {
            for x in 0..width {
                let chroma_offset = (y / 2) * chroma_stride + (x & !1);
                if chroma_offset + 1 >= chroma_size {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidData,
                        "V4L2 NV12 chroma plane has an invalid stride.",
                    ));
                }
                let dst = (y * width + x) * 4;
                yuv_to_bgra(
                    data[y * stride + x],
                    chroma[chroma_offset],
                    chroma[chroma_offset + 1],
                    format,
                    &mut bgra[dst..dst + 4],
                );
            }
        }
        return Ok(());
    }

    if pixel_format == "YU12" || pixel_format == "YV12" {
        let stride = if format.stride == 0 {
            width
        } else {
            format.stride as usize
        };
        let y_size = stride.checked_mul(height);
        let chroma_stride = stride.div_ceil(2);
        let chroma_height = height.div_ceil(2);
        let chroma_size = chroma_stride.checked_mul(chroma_height);
        let frame_size = y_size
            .zip(chroma_size)
            .and_then(|(y, c)| c.checked_mul(2).and_then(|two_c| y.checked_add(two_c)));
        if stride < width || !frame_size.is_some_and(|size| has_bytes(data, 0, size)) {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "V4L2 planar YUV frame is shorter than its reported dimensions.",
            ));
        }
        let y_size = y_size.unwrap();
        let chroma_size = chroma_size.unwrap();
        let first = &data[y_size..y_size + chroma_size];
        let second = &data[y_size + chroma_size..y_size + chroma_size * 2];
        let (u_plane, v_plane) = if pixel_format == "YU12" {
            (first, second)
        } else {
            (second, first)
        };
        for y in 0..height {
            for x in 0..width {
                let chroma_offset = (y / 2) * chroma_stride + x / 2;
                let dst = (y * width + x) * 4;
                yuv_to_bgra(
                    data[y * stride + x],
                    u_plane[chroma_offset],
                    v_plane[chroma_offset],
                    format,
                    &mut bgra[dst..dst + 4],
                );
            }
        }
        return Ok(());
    }

    let code = u32::from(format.fourcc).to_le_bytes();
    Err(io::Error::new(
        io::ErrorKind::Unsupported,
        format!(
            "Unsupported V4L2 pixel format: {}",
            String::from_utf8_lossy(&code)
        ),
    ))
}

pub fn resize_bilinear(
    source: &[u8],
    source_width: u32,
    source_height: u32,
    destination_width: u32,
    destination_height: u32,
) -> io::Result<Vec<u8>> {
    if source_width == 0 || source_height == 0 || destination_width == 0 || destination_height == 0
    {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "Cannot resize an empty video frame.",
        ));
    }
    let source_size = checked_output_size(source_width, source_height)?;
    if source.len() != source_size {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "Source frame length does not match its dimensions.",
        ));
    }
    let output_size = checked_output_size(destination_width, destination_height)?;
    let mut destination = vec![0; output_size];
    for y in 0..destination_height {
        let source_y =
            ((f64::from(y) + 0.5) * f64::from(source_height) / f64::from(destination_height) - 0.5)
                .clamp(0.0, f64::from(source_height - 1));
        let y0 = source_y as u32;
        let y1 = (y0 + 1).min(source_height - 1);
        let fy = source_y - f64::from(y0);
        for x in 0..destination_width {
            let source_x = ((f64::from(x) + 0.5) * f64::from(source_width)
                / f64::from(destination_width)
                - 0.5)
                .clamp(0.0, f64::from(source_width - 1));
            let x0 = source_x as u32;
            let x1 = (x0 + 1).min(source_width - 1);
            let fx = source_x - f64::from(x0);
            let pixels = [
                (y0 as usize * source_width as usize + x0 as usize) * 4,
                (y0 as usize * source_width as usize + x1 as usize) * 4,
                (y1 as usize * source_width as usize + x0 as usize) * 4,
                (y1 as usize * source_width as usize + x1 as usize) * 4,
            ];
            let out = (y as usize * destination_width as usize + x as usize) * 4;
            for channel in 0..4 {
                let top = f64::from(source[pixels[0] + channel]) * (1.0 - fx)
                    + f64::from(source[pixels[1] + channel]) * fx;
                let bottom = f64::from(source[pixels[2] + channel]) * (1.0 - fx)
                    + f64::from(source[pixels[3] + channel]) * fx;
                destination[out + channel] = (top * (1.0 - fy) + bottom * fy + 0.5) as u8;
            }
        }
    }
    Ok(destination)
}

#[cfg(test)]
mod tests {
    use super::*;
    use v4l::format::{Colorspace, FieldOrder, Flags, FourCC, Quantization, TransferFunction};

    fn test_format(width: u32, height: u32, fourcc: &[u8; 4], stride: u32) -> Format {
        Format {
            width,
            height,
            fourcc: FourCC::new(fourcc),
            field_order: FieldOrder::Any,
            stride,
            size: 0,
            flags: Flags::empty(),
            colorspace: Colorspace::JPEG,
            quantization: Quantization::FullRange,
            transfer: TransferFunction::Default,
        }
    }

    #[test]
    fn converts_rgb24_to_bgra() {
        let mut output = Vec::new();
        convert_frame(&[10, 20, 30], test_format(1, 1, b"RGB3", 3), &mut output).unwrap();
        assert_eq!(output, [30, 20, 10, 255]);
    }

    #[test]
    fn rejects_truncated_frames() {
        let mut output = Vec::new();
        assert!(convert_frame(&[], test_format(2, 1, b"YUYV", 4), &mut output).is_err());
    }

    #[test]
    fn converts_odd_width_yuyv_with_padded_final_pair() {
        let mut output = Vec::new();
        let frame = [32, 128, 64, 128, 96, 128, 0, 128];
        convert_frame(&frame, test_format(3, 1, b"YUYV", 8), &mut output).unwrap();
        assert_eq!(output.len(), 12);
        assert!(output[3] == 255 && output[7] == 255 && output[11] == 255);
    }

    #[test]
    fn resize_preserves_single_pixel() {
        assert_eq!(
            resize_bilinear(&[5, 6, 7, 255], 1, 1, 2, 2).unwrap(),
            [5, 6, 7, 255, 5, 6, 7, 255, 5, 6, 7, 255, 5, 6, 7, 255]
        );
    }
}
