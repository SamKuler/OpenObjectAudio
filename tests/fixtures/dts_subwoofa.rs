// SPDX-License-Identifier: Apache-2.0
// Test driver for the standalone Subwoofa sw-codec-dts Rust API.
// Input is interleaved signed Q23 in little-endian i32 slots. Emit raw
// encoder bytes without patching the header or extension components.
use std::io::{self, Read, Write};
use sw_codec_dts::container::exss::{exss_frame_xbr_xxch, exss_frame_xxch, ExssParams};
use sw_codec_dts::dca::dts96::{Dts96Config, Dts96Encoder};
use sw_codec_dts::dca::encoder::XxchParams;
use sw_codec_dts::dca::native::LayoutMap;
use sw_codec_dts::hra::stage::HraStage;
use sw_codec_dts::hra::xbr::XbrEncoder;
use sw_codec_dts::{Config, Encoder};

fn main() {
    let args: Vec<_> = std::env::args().collect();
    let rate: u32 = args[1].parse().unwrap();
    let blocks: usize = args[2].parse().unwrap();
    let amode: u8 = args[3].parse().unwrap();
    let bitrate: u32 = args[4].parse().unwrap();
    let layers = args[5].as_str();
    let high = layers.starts_with("x96");
    let extra = layers.starts_with("xxch");
    let with_xbr = layers.contains("xbr");
    let n = blocks * if high { 64 } else { 32 };
    let mut input = Vec::new();
    io::stdin().read_to_end(&mut input).unwrap();
    let count = if extra { 4 } else { 2 };
    let mut planes = vec![Vec::new(); count];
    for (i, word) in input.chunks_exact(4).enumerate() {
        planes[i % count].push(i32::from_le_bytes(word.try_into().unwrap()) as f64);
    }
    assert_eq!(input.len() % (4 * count * n), 0);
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
