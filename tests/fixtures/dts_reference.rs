// SPDX-License-Identifier: Apache-2.0
//! Compile this offline generator against harlettizer's hz-dca at
//! 831515549097b155e852a07a6b0d5645781f0484. See tests/dts_reference.py.
use hz_dca::core_decode::CoreDecoder;
use hz_dca::exss::{Coding, ExssHeader, Presentation};
use hz_dca::lossless::{self, Layout};
use hz_dca::master::{Config, Encoder};
use hz_dca::{encoder, split, xll};
use std::{
    env, fs,
    path::{Path, PathBuf},
};

// Isolate one channel per AU, then activate all channels together.
fn signal(au: i32, sample: i32, channel: i32) -> i32 {
    if au < 12 && au != channel {
        return 0;
    }
    let phase = ((au * 512 + sample) * (31 + 12 * channel) + 401 * channel) % 4096;
    let mut value = ((phase - 2048).abs() - 1024) * (113 + 23 * channel);
    if sample == 0 {
        value += (channel + 1) * 58331 * if channel % 2 == 0 { 1 } else { -1 };
    }
    value
}

// The original bed is silent. Any residual after removing the folded heights
// is a measurable error, including a single 24-bit LSB.
fn heights(au: i32, i: i32, channel: i32) -> i32 {
    if channel < 8 {
        return 0;
    }
    let h = channel - 8;
    let tri = |t: i32| (t * 13 % 1024 - 512).abs() - 256;
    match au {
        0 => [1, -1, 2, -2][h as usize] * if i % 2 == 0 { 1 } else { -1 },
        1 => [8_388_607, -8_388_608, -8_388_607, 8_388_606][((i / 128 + h) % 4) as usize],
        2 => (tri(i) + 37) * if h >= 2 { -14321 } else { 14321 } + h,
        3 if i == 113 * h + 1 => 5_915_137 + h,
        3 if i == 113 * h + 2 => -6_144_031 - h,
        4 => tri(i + 117 * h) * ((13 + h) * 1801) + (i * (151 + h) + 19) % 241,
        5 if i >= 256 => tri(2 * i + h) * 4123,
        6 => {
            let seed = ((h as u64 + 1) * 137 + i as u64 * 7117) ^ 0x7fdda533;
            let v = seed
                .wrapping_mul(6364136223846793005)
                .wrapping_add(1442695040888963407);
            (v >> 49) as i32 - 16384
        }
        _ => 0,
    }
}

fn master(units: i32, channels: usize, bits: u8, sample: fn(i32, i32, i32) -> i32) -> Vec<i32> {
    let mut pcm = Vec::new();
    for i in 0..units * 512 {
        for c in 0..channels {
            let value = sample(i / 512, i % 512, c as i32);
            // Quantize before encoding and store signed, left-aligned samples.
            pcm.push((value << 8) & (-1 << (32 - bits)));
        }
    }
    pcm
}

fn save(path: PathBuf, pcm: &[i32]) {
    let bytes: Vec<_> = pcm.iter().flat_map(|s| s.to_le_bytes()).collect();
    fs::write(path, bytes).unwrap();
}

fn encode(dir: &Path, name: &str, config: Config, pcm: &[i32]) -> Vec<u8> {
    let count = 512 * config.lossless.layout.channels();
    let mut encoder = Encoder::new(config).unwrap();
    let mut stream = Vec::new();
    for au in pcm.chunks(count) {
        encoder.encode(au, &mut stream).unwrap();
    }
    encoder.finish(&mut stream).unwrap();
    fs::write(dir.join(format!("{name}.dts")), &stream).unwrap();
    stream
}

// Two independent XLLs, each with its own Type 2 height extension.
// Programme order is reversed. Alternate wire order on every AU.
fn spatial_pair(first: &[u8], second: &[u8]) -> Vec<u8> {
    let mut result = Vec::new();
    for (i, (a, b)) in split::frames(first).zip(split::frames(second)).enumerate() {
        let inputs = [a.unwrap().exss.unwrap(), b.unwrap().exss.unwrap()];
        let mut header = ExssHeader::read(inputs[0]).unwrap();
        let fields = header.statics.as_mut().unwrap();
        fields.asset_count = 2;
        fields.presentations = [2, 1]
            .map(|mask| Presentation {
                active_substreams: 1,
                active_assets: vec![mask],
            })
            .to_vec();
        header.backward_core = vec![None; 2];
        header.assets.clear();
        header.asset_sizes.clear();
        let mut data = Vec::new();
        for id in [i % 2, 1 - i % 2] {
            let input = inputs[id];
            let src = ExssHeader::read(input).unwrap();
            let mut desc = src.assets[0].clone();
            desc.index = id as u8;
            desc.coding = Coding::Lossless(desc.coding.xll().unwrap().clone());
            header.assets.push(desc);
            header.asset_sizes.push(src.asset_sizes[0]);
            data.extend_from_slice(&input[src.header_size as usize..]);
        }
        header.fit().unwrap();
        header.size = header.header_size + data.len() as u32;
        result.extend(header.write().unwrap());
        result.extend(data);
    }
    result
}

// For each possible cut of the unbuffered 7.1.4 stream, measure what
// resetting the Core synthesis history changes in the first XLL block.
// The encoder's CoreDecoder reads the last encoded coefficients, so replay
// the Core encoder and require that it writes the actual transmitted bytes.
fn cold_core_delta(stream: &[u8], pcm: &[i32]) -> Vec<i32> {
    let config = Config::reference(Layout::SevenPointOneFour, 24);
    let (_, inverse) = xll::scale(config.lossless.fold.scale).unwrap();
    let scale = |sample: i32| {
        let value = (i64::from(sample) * i64::from(inverse) + 32768) >> 16;
        value.clamp(-8388608, 8388607) as i32
    };
    let mut mixer = lossless::Encoder::new(config.lossless).unwrap();
    let mut core = encoder::Encoder::new(config.core).unwrap();
    let mut continuous = CoreDecoder::new();
    let mut inputs = pcm.chunks_exact(12 * 512);
    let mut bytes = Vec::new();
    let mut delta = Vec::new();

    // The first input primes the analysis bank. AU n carries Core from
    // input n+1, with a silent input draining the last frame.
    core.encode(mixer.core_input(inputs.next().unwrap()), &mut bytes);
    for packet in split::frames(stream) {
        let frame = packet.unwrap();
        bytes.clear();
        let next = inputs.next().unwrap_or(&[0; 12 * 512]);
        core.encode(mixer.core_input(next), &mut bytes);
        assert_eq!(frame.core.unwrap(), bytes);
        continuous.decode(&core);
        let mut cold = CoreDecoder::new();
        cold.decode(&core);

        let exss = frame.exss.unwrap();
        let offset = ExssHeader::read(exss).unwrap().header_size as usize;
        let header = xll::Headers::read(&exss[offset..], true).unwrap();
        let independent = header.channel_sets[0].residual_encode;
        // Core WAV order L R C LFE Ls Rs maps to XLL C L R LFE Lss Rss.
        // The rear and height folds cancel in the difference. Round each
        // predictor separately on the encoder's 24-bit grid.
        for t in 0..512 {
            for (ch, bit) in [1, 2, 0, 3, 4, 5].into_iter().enumerate() {
                delta.push(if independent & (1 << bit) == 0 {
                    scale(cold.channel(ch)[t]) - scale(continuous.channel(ch)[t])
                } else {
                    0
                });
            }
        }
    }
    delta
}

fn main() {
    let dir = PathBuf::from(
        env::args_os()
            .nth(1)
            .expect("expected a new output directory"),
    );
    fs::create_dir(&dir).unwrap();
    for (name, layout, bits) in [
        ("ma_51_16", Layout::FivePointOne, 16),
        ("ma_51_24", Layout::FivePointOne, 24),
        ("ma_71_16", Layout::SevenPointOne, 16),
        ("ma_71_24", Layout::SevenPointOne, 24),
        ("x_714_24", Layout::SevenPointOneFour, 24),
    ] {
        let pcm = master(24, layout.channels(), bits, signal);
        encode(&dir, name, Config::reference(layout, bits), &pcm);
        save(dir.join(format!("{name}.s32le")), &pcm);
        // Force the simultaneous signals into earlier, quieter AUs.
        // The decoded frames keep the same timestamps and PCM.
        if bits == 24 {
            let mut config = Config::reference(layout, bits);
            // The 5.1 continuation descriptors lack a secondary flag.
            // dts_hra_ma_mix.py takes the Core and XLL payloads only.
            config.peak.ceiling = match layout {
                Layout::FivePointOne => 4_000_000,
                Layout::SevenPointOne => 5_000_000,
                _ => 7_000_000,
            };
            encode(&dir, &format!("{name}_smooth"), config, &pcm);
        }
        if layout == Layout::SevenPointOneFour {
            let stream = fs::read(dir.join("x_714_24.dts")).unwrap();
            save(
                dir.join("x_714_24_delta.q23le"),
                &cold_core_delta(&stream, &pcm),
            );
            let mut bed = Vec::new();
            for row in pcm.chunks_exact(12) {
                let mut mix = [0; 8];
                mix.copy_from_slice(&row[..8]);
                // Fold TFL, TFR, TBL, TBR into FL, FR, Lsr, Rsr in Q15.
                for (height, corner) in [0, 1, 4, 5].into_iter().enumerate() {
                    let h = i64::from(row[8 + height] >> 8);
                    mix[corner] += (((h * 23170 + 16384) >> 15) as i32) << 8;
                }
                bed.extend(mix);
            }
            save(dir.join("x_714_24_fold71.s32le"), &bed);
        }
    }

    let pcm = master(8, 12, 24, heights);
    save(dir.join("x_heights.s32le"), &pcm);
    let full = master(8, 12, 24, |au, i, ch| signal(12 + au, i, ch));
    save(dir.join("x_full.s32le"), &full);
    let mut independent = Config::reference(Layout::SevenPointOneFour, 24);
    independent.lossless.residual = false;
    let direct = encode(&dir, "x_full", independent, &full);
    for exponent in 1..=8 {
        let mut config = Config::reference(Layout::SevenPointOneFour, 24);
        config.lossless.segments_log2 = exponent;
        config.lossless.scalable_lsbs = exponent % 2 == 1;
        config.lossless.residual = false;
        let segments = 1 << exponent;
        let source = encode(&dir, &format!("x_segments_{segments}"), config, &pcm);
        fs::write(
            dir.join(format!("x_pair_{segments}.dts")),
            spatial_pair(&direct, &source),
        )
        .unwrap();
    }
}
