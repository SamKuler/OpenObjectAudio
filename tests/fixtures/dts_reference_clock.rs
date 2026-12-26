// SPDX-License-Identifier: Apache-2.0
//! Offline DTS vectors for tests/dts_reference_clock.py. Build with
//! harlettizer 14894ce38e7c2229b3f88ec92ef608c82f1ab942, edition 2024.
use hz_dca::{
    core_decode::CoreDecoder,
    encoder,
    exss::ExssHeader,
    lossless::{CoreResidual, Layout},
    master::{Config, Encoder},
    navigation::Navigation,
    split, xll,
};
use std::{env, fs, path::Path};

const AUS: usize = 24;

fn save(dir: &Path, name: &str, pcm: &[i32]) {
    let bytes: Vec<_> = pcm.iter().flat_map(|s| s.to_le_bytes()).collect();
    fs::write(dir.join(format!("{name}.s32le")), bytes).unwrap();
}

// Channel-specific slopes precede a broadband burst. The smaller
// opening packets leave room for the encoder to send data ahead.
fn stimulus(frames: usize, channels: usize, mut seed: u32) -> Vec<i32> {
    let mut pcm = Vec::new();
    for i in 0..frames {
        for c in 0..channels {
            seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            let v = if i < frames / 2 {
                let phase = (i * (17 + 6 * c) + c * 97) as i32 & 2047;
                ((phase - 1024).abs() - 512) * (135 + c as i32 * 27)
            } else {
                (seed as i32) >> 11
            };
            pcm.push(v << 8);
        }
    }
    pcm
}

// Save the external encoder's own reconstructed Core samples in WAV
// order. A lossy stream has a different reference from its input PCM.
fn stereo(dir: &Path, rate: u32) {
    let config = encoder::Config {
        layout: encoder::Layout::Stereo,
        sample_rate: rate,
        bit_rate: rate * 16,
        adpcm: true,
        pcm_resolution_code: 6,
        ..encoder::Config::reference_five_one()
    };
    let mut core = encoder::Encoder::new(config).unwrap();
    let mut decoder = CoreDecoder::new();
    let mut data = Vec::new();
    let mut decoded = Vec::new();
    let pcm = stimulus(AUS * 512 * rate as usize / 48000, 2, rate);
    for input in pcm.chunks_exact(1024) {
        core.encode(input, &mut data);
        decoder.decode(&core);
        for i in 0..512 {
            decoded.extend([decoder.channel(0)[i] << 8, decoder.channel(1)[i] << 8]);
        }
    }
    fs::write(dir.join(format!("core_{rate}.dts")), data).unwrap();
    save(dir, &format!("core_{rate}"), &decoded);
}

fn encode(dir: &Path, name: &str, layout: Layout, ceilings: &[Option<u32>]) {
    let pcm = stimulus(AUS * 512, layout.channels(), 17041);
    save(dir, name, &pcm);
    for &limit in ceilings {
        let mut config = Config::reference(layout, 24);
        config.lossless.residual = CoreResidual::Always;
        config.core.adpcm = true;
        if let Some(rate) = limit {
            config.peak.ceiling = rate;
        }
        let mut writer = Encoder::new(config).unwrap();
        let mut data = Vec::new();
        for au in pcm.chunks_exact(512 * layout.channels()) {
            writer.encode(au, &mut data).unwrap();
        }
        writer.finish(&mut data).unwrap();
        let suffix = if limit.is_some() { "_smooth" } else { "" };
        fs::write(dir.join(format!("{name}{suffix}.dts")), &data).unwrap();
        let fixed = layout == Layout::SevenPointOneFour;
        // With two channel sets the encoder codes the first AU independently.
        let count = AUS - usize::from(fixed);
        assert_eq!(writer.against_core(), (count * 6) as u64);
        eprintln!(
            "{name}{suffix}: {count} full-residual AUs, {:?}, {:?}",
            writer.rate(),
            writer.extension_reach()
        );
        if limit.is_some() {
            continue;
        }
        let mut wide = 0;
        for (i, packet) in split::frames(&data).enumerate() {
            let exss = packet.unwrap().exss.unwrap();
            let header = ExssHeader::read(exss).unwrap();
            let bytes = &exss[header.header_size as usize..];
            let xll = xll::Headers::read(bytes, true).unwrap();
            assert_eq!(
                xll.channel_sets[0].residual_encode,
                if fixed && i == 0 { 63 } else { 0 }
            );
            if fixed {
                let nav = Navigation::read(header.assets[0].tail.word64(2).unwrap()).unwrap();
                assert_eq!(nav.offset + nav.size, bytes.len());
                wide += usize::from(nav.offset > 8188 && nav.size > 4116);
            }
        }
        if fixed {
            assert!(wide > 0);
            eprintln!("{wide} AUs use both the twelfth offset bit and the eleventh size bit");
        }
    }
}

fn main() {
    let path = env::args_os().nth(1).unwrap();
    let dir = Path::new(&path);
    fs::create_dir(dir).unwrap();
    stereo(dir, 12000);
    stereo(dir, 24000);
    encode(dir, "ma_51", Layout::FivePointOne, &[None]);
    encode(
        dir,
        "fixed_714",
        Layout::SevenPointOneFour,
        &[None, Some(11_000_000)],
    );
}
