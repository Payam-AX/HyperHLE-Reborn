/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0.
 * If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */
//! Decoder for AIFF and AIFF-C (`.aif`, `.aiff`, `.aifc`) files.
//!
//! Symphonia's AIFF demuxer only handles plain big-endian PCM, so iOS apps that
//! ship AIFF-C sound effects (e.g. World of Goo, whose `.aifc` files fail with
//! "aifc: compression type not supported") end up silent. This decoder handles
//! the compression types seen in practice:
//!
//! - `NONE` / `twos`: big-endian signed PCM (8/16/24/32-bit)
//! - `sowt`: little-endian signed PCM
//! - `fl32` / `FL32`: 32-bit big-endian float PCM
//! - `ima4`: Apple IMA4 ADPCM (4:1)
//! - `ulaw` / `ULAW`, `alaw` / `ALAW`: G.711 companded audio
//!
//! Output is 16-bit little-endian interleaved PCM, in the same shape that
//! [`SymphoniaDecodedToPcm`] uses for the other decoders.
//!
//! Format reference: Apple's "Audio Interchange File Format: AIFF" (1989) and
//! the AIFF-C draft specification (1991).

use super::caf_decoder::{alaw_to_linear, ulaw_to_linear};
use super::ima4::decode_ima4;
use super::symphonia_formats::SymphoniaDecodedToPcm;
use std::io::Cursor;
use std::panic::AssertUnwindSafe;

/// Returns true if `bytes` starts with an AIFF or AIFF-C `FORM` header.
pub fn is_aiff(bytes: &[u8]) -> bool {
    bytes.len() >= 12 && &bytes[0..4] == b"FORM" && matches!(&bytes[8..12], b"AIFF" | b"AIFC")
}

pub fn decode_aiff_to_pcm(file: Cursor<Vec<u8>>) -> Result<SymphoniaDecodedToPcm, ()> {
    let bytes = file.into_inner();
    match std::panic::catch_unwind(AssertUnwindSafe(|| decode_inner(&bytes))) {
        Ok(Ok(pcm)) => Ok(pcm),
        Ok(Err(why)) => {
            log!("aifc_decoder: refusing this AIFF file: {}", why);
            Err(())
        }
        Err(_) => {
            log!("aifc_decoder: panic while decoding AIFF (falling through)");
            Err(())
        }
    }
}

/// Decode an 80-bit IEEE 754 extended-precision big-endian float (used for the
/// sample rate in the `COMM` chunk).
fn read_extended(b: &[u8]) -> f64 {
    let sign_exp = u16::from_be_bytes([b[0], b[1]]);
    let exponent = (sign_exp & 0x7fff) as i32;
    let mantissa = u64::from_be_bytes(b[2..10].try_into().unwrap());
    if exponent == 0 && mantissa == 0 {
        return 0.0;
    }
    let value = (mantissa as f64) * 2f64.powi(exponent - 16383 - 63);
    if sign_exp & 0x8000 != 0 {
        -value
    } else {
        value
    }
}

fn decode_inner(bytes: &[u8]) -> Result<SymphoniaDecodedToPcm, &'static str> {
    if !is_aiff(bytes) {
        return Err("not an AIFF/AIFF-C file");
    }
    let is_aifc = &bytes[8..12] == b"AIFC";

    let mut comm: Option<(u16, u32, u16, f64, [u8; 4])> = None;
    let mut ssnd: Option<&[u8]> = None;

    let mut pos = 12usize;
    while pos + 8 <= bytes.len() {
        let id = &bytes[pos..pos + 4];
        let size = u32::from_be_bytes(bytes[pos + 4..pos + 8].try_into().unwrap()) as usize;
        let body_start = pos + 8;
        let body_end = body_start.saturating_add(size).min(bytes.len());
        let body = &bytes[body_start..body_end];
        match id {
            b"COMM" => {
                if body.len() < 18 {
                    return Err("COMM chunk too short");
                }
                let channels = u16::from_be_bytes([body[0], body[1]]);
                let frames = u32::from_be_bytes(body[2..6].try_into().unwrap());
                let bits = u16::from_be_bytes([body[6], body[7]]);
                let rate = read_extended(&body[8..18]);
                let comp: [u8; 4] = if is_aifc {
                    if body.len() < 22 {
                        return Err("AIFC COMM chunk too short");
                    }
                    body[18..22].try_into().unwrap()
                } else {
                    *b"NONE"
                };
                comm = Some((channels, frames, bits, rate, comp));
            }
            b"SSND" => {
                if body.len() < 8 {
                    return Err("SSND chunk too short");
                }
                let offset = u32::from_be_bytes(body[0..4].try_into().unwrap()) as usize;
                let data_start = 8usize.saturating_add(offset).min(body.len());
                ssnd = Some(&body[data_start..]);
            }
            _ => {}
        }
        // Chunks are padded to an even size.
        pos = body_start.saturating_add(size).saturating_add(size & 1);
    }

    let (channels, frames, bits, rate, comp) = comm.ok_or("no COMM chunk")?;
    let data = ssnd.ok_or("no SSND chunk")?;
    let sample_rate = rate.round() as u32;
    if channels == 0 || sample_rate == 0 {
        return Err("zero channels or sample rate");
    }
    let ch = channels as usize;
    let frames = frames as usize;

    log!(
        "aifc_decoder: compression={:?}, sample_rate={}, channels={}, bits={}, frames={}",
        String::from_utf8_lossy(&comp),
        sample_rate,
        channels,
        bits,
        frames
    );

    let mut out: Vec<u8> = Vec::new();
    match &comp {
        b"NONE" | b"twos" | b"sowt" => {
            let little = &comp == b"sowt";
            let width = match bits {
                1..=8 => 1usize,
                9..=16 => 2,
                17..=24 => 3,
                25..=32 => 4,
                _ => return Err("unsupported PCM sample size"),
            };
            let n = (data.len() / width).min(frames.saturating_mul(ch));
            out.reserve(n * 2);
            for s in data.chunks_exact(width).take(n) {
                let v: i16 = match (width, little) {
                    (1, _) => ((s[0] as i8 as i16) << 8) as i16,
                    (2, false) => i16::from_be_bytes([s[0], s[1]]),
                    (2, true) => i16::from_le_bytes([s[0], s[1]]),
                    (3, false) => i16::from_be_bytes([s[0], s[1]]),
                    (3, true) => i16::from_le_bytes([s[1], s[2]]),
                    (4, false) => i16::from_be_bytes([s[0], s[1]]),
                    (4, true) => i16::from_le_bytes([s[2], s[3]]),
                    _ => unreachable!(),
                };
                out.extend_from_slice(&v.to_le_bytes());
            }
        }
        b"fl32" | b"FL32" => {
            let n = (data.len() / 4).min(frames.saturating_mul(ch));
            for s in data.chunks_exact(4).take(n) {
                let f = f32::from_be_bytes([s[0], s[1], s[2], s[3]]);
                let v = (f.clamp(-1.0, 1.0) * 32767.0) as i16;
                out.extend_from_slice(&v.to_le_bytes());
            }
        }
        b"ulaw" | b"ULAW" | b"alaw" | b"ALAW" => {
            let ulaw = matches!(&comp, b"ulaw" | b"ULAW");
            let n = data.len().min(frames.saturating_mul(ch));
            for &b in &data[..n] {
                let v = if ulaw { ulaw_to_linear(b) } else { alaw_to_linear(b) };
                out.extend_from_slice(&v.to_le_bytes());
            }
        }
        b"ima4" => {
            if ch > 2 {
                return Err("IMA4 with >2 channels is not supported");
            }
            // Each 64-frame block is stored as one 34-byte packet per channel,
            // channels interleaved block by block.
            let block = 34 * ch;
            let mut decoded: Vec<[i16; 64]> = Vec::new();
            for blk in data.chunks_exact(block) {
                for c in 0..ch {
                    let pkt: &[u8; 34] = blk[c * 34..(c + 1) * 34].try_into().unwrap();
                    decoded.push(decode_ima4(pkt));
                }
            }
            let blocks = decoded.len() / ch;
            let total_frames = (blocks * 64).min(if frames > 0 { frames } else { usize::MAX });
            out.reserve(total_frames * ch * 2);
            for f in 0..total_frames {
                for c in 0..ch {
                    let v = decoded[(f / 64) * ch + c][f % 64];
                    out.extend_from_slice(&v.to_le_bytes());
                }
            }
        }
        _ => return Err("unsupported AIFF-C compression type"),
    }

    if out.is_empty() {
        return Err("decoded no audio data");
    }
    Ok(SymphoniaDecodedToPcm {
        bytes: out,
        sample_rate,
        channels: channels as u32,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn make_aifc(comp: &[u8; 4], channels: u16, frames: u32, bits: u16, data: &[u8]) -> Vec<u8> {
        let mut comm = Vec::new();
        comm.extend_from_slice(&channels.to_be_bytes());
        comm.extend_from_slice(&frames.to_be_bytes());
        comm.extend_from_slice(&bits.to_be_bytes());
        // 44100 Hz as 80-bit extended: 0x400E AC44 0000 0000 0000
        comm.extend_from_slice(&[0x40, 0x0E, 0xAC, 0x44, 0, 0, 0, 0, 0, 0]);
        comm.extend_from_slice(comp);
        comm.extend_from_slice(&[0, 0]); // empty pstring + pad
        let mut ssnd = vec![0u8; 8];
        ssnd.extend_from_slice(data);
        let mut body = b"AIFC".to_vec();
        body.extend_from_slice(b"COMM");
        body.extend_from_slice(&(comm.len() as u32).to_be_bytes());
        body.extend_from_slice(&comm);
        body.extend_from_slice(b"SSND");
        body.extend_from_slice(&(ssnd.len() as u32).to_be_bytes());
        body.extend_from_slice(&ssnd);
        let mut file = b"FORM".to_vec();
        file.extend_from_slice(&(body.len() as u32).to_be_bytes());
        file.extend_from_slice(&body);
        file
    }

    #[test]
    fn extended_44100() {
        assert_eq!(read_extended(&[0x40, 0x0E, 0xAC, 0x44, 0, 0, 0, 0, 0, 0]), 44100.0);
    }

    #[test]
    fn sowt_pcm() {
        let f = make_aifc(b"sowt", 1, 2, 16, &[0x01, 0x00, 0xFF, 0x7F]);
        let pcm = decode_aiff_to_pcm(Cursor::new(f)).unwrap();
        assert_eq!(pcm.sample_rate, 44100);
        assert_eq!(pcm.bytes, vec![0x01, 0x00, 0xFF, 0x7F]);
    }

    #[test]
    fn ima4_silence_length() {
        // One 64-frame mono block with a zeroed packet.
        let f = make_aifc(b"ima4", 1, 64, 16, &[0u8; 34]);
        let pcm = decode_aiff_to_pcm(Cursor::new(f)).unwrap();
        assert_eq!(pcm.bytes.len(), 64 * 2);
    }
}
