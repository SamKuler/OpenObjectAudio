// SPDX-License-Identifier: Apache-2.0
//! Independent DTS clocks and programme selection vectors. Build with
//! harlettizer 14894ce38e7c2229b3f88ec92ef608c82f1ab942, edition 2024.
use hz_dca::{
    bits::Bits,
    core_decode::CoreDecoder,
    encoder,
    exss::{Coding, ExssHeader, Presentation},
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

fn master(config: Config, pcm: &[i32]) -> (Encoder, Vec<u8>) {
    let block = 512 * config.lossless.layout.channels();
    let mut writer = Encoder::new(config).unwrap();
    let mut data = Vec::new();
    for au in pcm.chunks_exact(block) {
        writer.encode(au, &mut data).unwrap();
    }
    writer.finish(&mut data).unwrap();
    (writer, data)
}

fn encode(dir: &Path, name: &str, layout: Layout, ceilings: &[Option<u32>]) -> Vec<i32> {
    let pcm = stimulus(AUS * 512, layout.channels(), 17041);
    save(dir, name, &pcm);
    for &limit in ceilings {
        let mut config = Config::reference(layout, 24);
        config.lossless.residual = CoreResidual::Always;
        config.core.adpcm = true;
        if let Some(rate) = limit {
            config.peak.ceiling = rate;
        }
        let (writer, data) = master(config, &pcm);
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
    pcm
}

// Only asset 0 uses the separate Core. Asset 1's six channels
// travel in a self-contained XLL component. The encoder writes the two
// original streams and its ExSS writer describes their unchanged payloads.
fn programmes(dir: &Path, five: &[i32]) {
    let fixed = fs::read(dir.join("fixed_714_smooth.dts")).unwrap();
    let mut config = Config::reference(Layout::FivePointOne, 24);
    config.lossless.residual = CoreResidual::Never;
    let (writer, independent) = master(config, five);
    assert_eq!(writer.against_core(), 0);
    fs::write(dir.join("independent.dts"), &independent).unwrap();

    let mut stream = Vec::new();
    let mut index = String::new();
    let pairs = split::frames(&fixed).zip(split::frames(&independent));
    for (i, (a, b)) in pairs.enumerate() {
        let (a, b) = (a.unwrap(), b.unwrap());
        let (left, right) = (a.exss.unwrap(), b.exss.unwrap());
        let mut header = ExssHeader::read(left).unwrap();
        let other = ExssHeader::read(right).unwrap();
        let mut data = [
            &left[header.header_size as usize..],
            &right[other.header_size as usize..],
        ];
        let xll = header.assets[0].coding.xll().unwrap();
        let due = xll
            .sync
            .as_ref()
            .map_or(-1, |s| (i + s.delay_frames as usize) as i32);
        index.push_str(&format!("{} {} {} {due}\n", a.at, b.at, stream.len()));

        let mut second = other.assets.into_iter().next().unwrap();
        second.index = 1;
        second.coding = Coding::Lossless(second.coding.xll().unwrap().clone());
        let fields = header.statics.as_mut().unwrap();
        fields.asset_count = 2;
        fields.presentations.insert(
            0,
            Presentation {
                active_substreams: 1,
                active_assets: vec![2],
            },
        );
        header.backward_core.insert(0, None);
        header.assets.push(second);
        header.asset_sizes.push(other.asset_sizes[0]);
        if i % 2 == 1 {
            header.assets.reverse();
            header.asset_sizes.reverse();
            data.reverse();
        }
        header.reserved = Bits::new();
        header.fit().unwrap();
        header
            .reserved
            .pad(8 * ((4 - header.header_size % 4) % 4) as usize);
        header.fit().unwrap();
        header.size = header.header_size + header.asset_sizes.iter().sum::<u32>();
        stream.extend(a.core.unwrap());
        stream.extend(header.write().unwrap());
        for payload in data {
            stream.extend(payload);
        }
    }
    fs::write(dir.join("programmes.dts"), stream).unwrap();
    fs::write(dir.join("programmes.txt"), index).unwrap();
}

fn main() {
    let path = env::args_os().nth(1).unwrap();
    let dir = Path::new(&path);
    fs::create_dir(dir).unwrap();
    stereo(dir, 12000);
    stereo(dir, 24000);
    let five = encode(dir, "ma_51", Layout::FivePointOne, &[None]);
    encode(
        dir,
        "fixed_714",
        Layout::SevenPointOneFour,
        &[None, Some(11_000_000)],
    );
    programmes(dir, &five);
}
