// SPDX-License-Identifier: Apache-2.0
// Test driver for the standalone Subwoofa sw-codec-dts Rust API.
// Input uses signed little-endian i32 slots (Q23 for lossy streams).
// XLL and MA prefix each packet with its length for independent ExSS packing.
use std::io::{self, Read, Write};
use sw_codec_dts::container::exss::{exss_frame_xbr_xxch, exss_frame_xxch, ExssParams};
use sw_codec_dts::dca::dts96::{Dts96Config, Dts96Encoder};
use sw_codec_dts::dca::encoder::XxchParams;
use sw_codec_dts::dca::native::LayoutMap;
use sw_codec_dts::hra::stage::HraStage;
use sw_codec_dts::hra::xbr::XbrEncoder;
use sw_codec_dts::{Config, Encoder};

fn read_planes<T: From<i32> + Clone>(channels: usize, frame_size: usize) -> Vec<Vec<T>> {
    let mut input = Vec::new();
    io::stdin().read_to_end(&mut input).unwrap();
    assert_eq!(input.len() % (4 * channels * frame_size), 0);
    let mut planes = vec![Vec::new(); channels];
    for (i, word) in input.chunks_exact(4).enumerate() {
        planes[i % channels].push(i32::from_le_bytes(word.try_into().unwrap()).into());
    }
    planes
}

fn lossless(sample_rate: u32, bit_res: u32, frame_samples: usize, mask: u32) {
    use sw_codec_dts::lossless::xll::{SetCfg, XllConfig, XllEncoder};
    let channels = mask.count_ones() as usize;
    let mut encoder = XllEncoder::new(XllConfig {
        bit_res,
        sample_rate,
        frame_samples,
        sets: vec![SetCfg {
            channels,
            ch_mask: mask,
            matrix: None,
            residual_of_core: false,
            dmix: None,
        }],
        effort: Default::default(),
    });
    let planes = read_planes::<i32>(channels, frame_samples);
    let mut output = io::stdout().lock();
    for start in (0..planes[0].len()).step_by(frame_samples) {
        let frame: Vec<_> = planes.iter().map(|v| v[start..start + frame_samples].to_vec()).collect();
        let packet = encoder.encode_frame(&frame);
        output.write_all(&(packet.len() as u32).to_le_bytes()).unwrap();
        output.write_all(&packet).unwrap();
    }
}

fn master(layout: &str, sample_rate: u32, bit_res: u32, x96: bool, embed_stereo: bool) {
    use sw_codec_dts::lossless::ma::map_layout_with;
    use sw_codec_dts::lossless::ma_core::{MaCoreConfig, MaCoreEncoder};
    use sw_core::{ChannelLayout, Downmix};

    let layout = ChannelLayout::find(layout).unwrap();
    let downmix = Downmix { embed_stereo, ..Default::default() };
    let map = map_layout_with(layout, &downmix);
    let mut encoder = MaCoreEncoder::new(MaCoreConfig {
        layout,
        sample_rate,
        bit_res,
        core_bitrate: 1_509_000,
        dialnorm: 0,
        x96,
        wide_remap: false,
        downmix,
        effort: Default::default(),
    })
    .unwrap();
    let planes = read_planes::<i32>(map.order.len(), encoder.frame_samples());
    let ordered: Vec<_> = map.order.iter().map(|&i| planes[i].clone()).collect();
    let mut output = io::stdout().lock();
    for packet in encoder.push(&ordered).into_iter().chain(encoder.finish()) {
        output.write_all(&(packet.len() as u32).to_le_bytes()).unwrap();
        output.write_all(&packet).unwrap();
    }
}

fn main() {
    let args: Vec<_> = std::env::args().collect();
    if args[1] == "ma" {
        return master(
            &args[2],
            args[3].parse().unwrap(),
            args[4].parse().unwrap(),
            args[5] == "x96",
            args[6] == "stereo",
        );
    }
    if args[1] == "xll" {
        return lossless(
            args[2].parse().unwrap(),
            args[3].parse().unwrap(),
            args[4].parse().unwrap(),
            args[5].parse().unwrap(),
        );
    }
    let rate: u32 = args[1].parse().unwrap();
    let blocks: usize = args[2].parse().unwrap();
    let amode: u8 = args[3].parse().unwrap();
    let bitrate: u32 = args[4].parse().unwrap();
    let layers = args[5].as_str();
    let high = layers.starts_with("x96");
    let extra = layers.starts_with("xxch");
    let with_xbr = layers.contains("xbr");
    let n = blocks * if high { 64 } else { 32 };
    let count = if extra { 4 } else { 2 };
    let planes = read_planes::<f64>(count, n);
    let exss = ExssParams {
        sample_rate: if high { 2 * rate } else { rate },
        channels: count,
        bit_res: 24,
        spk_mask: if extra { 0x42 } else { 2 },
        with_core: true,
        dialnorm: 0,
        frame_duration_code: (blocks / 16 - 1) as u32,
        x96_in_core: high,
        xch_in_core: false,
        secondary: false,
        extras: Default::default(),
    };
    let mut output = io::BufWriter::new(io::stdout().lock());
    if high {
        let map = LayoutMap {
            amode,
            order: vec![0, 1],
            lfe: None,
        };
        let mut enc = Dts96Encoder::new(Dts96Config {
            map,
            bitrate,
            dialnorm: 0,
            pcm_bits: 24,
            x96_bytes: 50 * blocks,
            core_rate: rate,
            blocks,
            es: false,
            aux: None,
        })
        .unwrap();
        if with_xbr {
            enc.set_hra(HraStage::new(2500, rate, blocks * 32, blocks, exss));
        }
        for packet in enc.push(&planes).into_iter().chain(enc.finish()) {
            output.write_all(&packet).unwrap();
        }
    } else {
        let cfg = Config {
            sample_rate: rate,
            amode,
            channels: 2,
            lfe: false,
            bitrate,
            dialnorm: 0,
            pcm_bits: 24,
            es: false,
            xch: false,
            perfect: true,
            blocks,
        };
        let mut enc = Encoder::new(cfg.clone()).unwrap();
        enc.keep_residual = with_xbr;
        assert_eq!(enc.delay(), 480);
        let frames = (0..planes[0].len()).step_by(n).map(|i| {
            planes
                .iter()
                .map(|p| p[i..i + n].to_vec())
                .collect::<Vec<_>>()
        });
        if extra {
            // Request two discrete rear speakers. All coded layers and
            // their ExSS directory come from the external library.
            let mut rear = Encoder::new(Config { amode: 2, ..cfg }).unwrap();
            let params = XxchParams {
                core_mask: 6,
                spk_mask: 0x180,
                mask_bits: 9,
                dmix: None,
            };
            let xbr = XbrEncoder::new(blocks);
            for block in frames {
                let core = enc.encode_frame(&block[..2]);
                let xxch = rear.encode_xxch(&block[2..], 64 * blocks, &params);
                let ext = if with_xbr {
                    let mut correction = xbr.encode(&enc.last_residual, 96 * blocks);
                    // Reserve the full word-aligned XBR slot before XXCH.
                    correction.resize(96 * blocks, 0);
                    exss_frame_xbr_xxch(&exss, &correction, &xxch)
                } else {
                    exss_frame_xxch(&exss, &xxch)
                };
                output.write_all(&core).unwrap();
                output.write_all(&ext).unwrap();
            }
        } else {
            let mut hra = HraStage::new(2500, rate, n, blocks, exss);
            if layers == "xbr-split" {
                hra.set_split(vec![1, 1]);
            }
            for block in frames {
                let core = enc.encode_frame(&block);
                output
                    .write_all(&hra.wrap(core, &enc.last_residual))
                    .unwrap();
            }
        }
    }
}
