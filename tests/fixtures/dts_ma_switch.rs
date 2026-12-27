// SPDX-License-Identifier: Apache-2.0
//! Offline driver for harlettizer 14894ce. The host sets the programme
//! masks, physical order and matrices. The external writer packs the
//! descriptors, sizes and CRCs, retaining its original XLL timing.
use hz_core::bits_read::BitReader;
use hz_dca::{
    bits::Bits,
    exss::{AssetMixing, Coding, ExssHeader, MixingConfig},
    lossless::Layout,
    master::{Config, Encoder},
    split::{self, Frame},
    xll,
};
use std::{env, fs, path::Path};

const CODES: [u8; 4] = [61, 55, 49, 43];
const MASKS: [u8; 8] = [3, 7, 6, 5, 6, 3, 5, 7];

fn encode(layout: Layout, pcm: &[i32], ceiling: u32) -> Vec<u8> {
    let mut config = Config::reference(layout, 24);
    config.core.adpcm = true;
    config.peak.ceiling = ceiling;
    let mut enc = Encoder::new(config).unwrap();
    let mut data = Vec::new();
    for block in pcm.chunks_exact(512 * layout.channels()) {
        enc.encode(block, &mut data).unwrap();
    }
    enc.finish(&mut data).unwrap();
    data
}

fn track(dir: &Path, id: usize) -> Vec<u8> {
    let (layout, limit) = if id == 2 {
        (Layout::SevenPointOneFour, 11_000_000)
    } else {
        (Layout::SevenPointOne, 7_000_000)
    };
    let raw = fs::read(dir.join(format!("in{id}.s32"))).unwrap();
    let pcm: Vec<_> = raw
        .chunks_exact(4)
        .map(|x| i32::from_le_bytes(x.try_into().unwrap()))
        .collect();
    // Compare each original Core and the concatenated XLL bytes. Use
    // the unsmoothed counterpart for the residual masks and due lengths.
    let plain = encode(layout, &pcm, 24_500_000);
    let smooth = encode(layout, &pcm, limit);
    let (mut a, mut b) = (Vec::new(), Vec::new());
    for (i, (p, q)) in split::frames(&plain).zip(split::frames(&smooth)).enumerate() {
        let (p, q) = (p.unwrap(), q.unwrap());
        assert_eq!(p.core, q.core);
        let (full, packed) = (p.exss.unwrap(), q.exss.unwrap());
        let hf = ExssHeader::read(full).unwrap();
        let hq = ExssHeader::read(packed).unwrap();
        let payload = &full[hf.header_size as usize..];
        let residual = xll::Headers::read(payload, true).unwrap().channel_sets[0].residual_encode;
        let sync = &hq.assets[0].coding.xll().unwrap().sync;
        let (offset, delay) = sync
            .as_ref()
            .map_or((-1, 0), |s| (s.sync_offset as i32, s.delay_frames));
        println!(
            "track {id} {i} {} {residual} {offset} {delay} {} {}",
            q.at,
            payload.len(),
            packed.len() - hq.header_size as usize
        );
        a.extend_from_slice(payload);
        b.extend_from_slice(&packed[hq.header_size as usize..]);
    }
    assert_eq!(a, b);
    fs::write(dir.join(format!("source{id}.dts")), &smooth).unwrap();
    smooth
}

// Table 7-10. Map the eight full-bed signals in speaker-bit order.
// The embedded six-channel downmix has its own six unused map entries.
fn matrix(i: usize, id: usize) -> AssetMixing {
    let mut map: Vec<_> = (0..8)
        .map(|src| {
            let dst = (src + id + 2 * i) % 8;
            (1u32 << dst, vec![CODES[(i + id + src) % 4]])
        })
        .collect();
    map.resize(14, (0, vec![]));
    AssetMixing {
        external: false,
        post_gain: 30,
        drc_prior_mode: 2,
        drc_prior_value: 0,
        per_channel_scaling: false,
        scaling: vec![61],
        maps: vec![map],
    }
}

fn mix(i: usize, variant: usize, tracks: [&Frame; 3], out: &mut Vec<u8>) {
    let active = MASKS[(i + variant / 2) % MASKS.len()];
    let primary = active.trailing_zeros() as usize;
    let mut header = ExssHeader::read(tracks[0].exss.unwrap()).unwrap();
    let fields = header.statics.as_mut().unwrap();
    let day = 48000 * 86400u64;
    fields.timecode = Some((day + 512 * i as u64 - 512 * 17) % day);
    fields.presentations[0].active_assets[0] = active;
    fields.asset_count = 3;
    fields.mixing = Some(MixingConfig {
        adjustment_level: 0,
        mask_width_code: 2,
        layouts: vec![0x84b],
    });
    header.backward_core = vec![None];
    header.assets.clear();
    header.asset_sizes.clear();
    header.reserved = Bits::new();
    let mut data = Vec::new();
    for slot in 0..3 {
        let id = (i + slot * (1 + i % 2)) % 3;
        let core = tracks[id].core.unwrap();
        let exss = tracks[id].exss.unwrap();
        let entry = ExssHeader::read(exss).unwrap();
        // Select only the primary 7.1 bed in this programme, including
        // the folded bed of the 7.1.4 original. Replace the descriptor
        // tail with the controls for this mixed presentation.
        let mut desc = entry.assets[0].clone();
        desc.index = id as u8;
        if id == primary {
            // Table 7-7 direct primary scale, secondary and Rev2 flags.
            let row = [0x80 | CODES[(i + id) % 4], 0];
            desc.tail = Bits::read(&mut BitReader::new(&row), 10).unwrap();
        } else {
            desc.mixing = Some(matrix(i, id));
            desc.tail = Bits::zeroes(2);
        }
        let start = data.len();
        if id == 0 && variant % 2 == 1 && i % 2 == 0 {
            out.extend_from_slice(core);
        } else {
            // Construction 21 uses the ExSS Core sync word.
            let Coding::Components {
                mask, core: inner, ..
            } = &mut desc.coding
            else {
                panic!()
            };
            *mask = 0x210;
            *inner = Some((core.len() as u32, Some(0)));
            data.extend_from_slice(&0x02b09261u32.to_be_bytes());
            data.extend_from_slice(&core[4..]);
        }
        data.extend_from_slice(&exss[entry.header_size as usize..]);
        header.asset_sizes.push((data.len() - start) as u32);
        header.assets.push(desc);
    }
    header.fit().unwrap();
    header
        .reserved
        .pad(8 * ((4 - header.header_size % 4) % 4) as usize);
    header.fit().unwrap();
    header.size = header.header_size + data.len() as u32;
    out.extend(header.write().unwrap());
    out.extend(data);
}

fn main() {
    let root = env::args_os().nth(1).unwrap();
    let dir = Path::new(&root);
    let sources = [0, 1, 2].map(|id| track(dir, id));
    let streams = sources
        .each_ref()
        .map(|s| split::frames(s).map(Result::unwrap).collect::<Vec<_>>());
    for variant in 0..4 {
        let mut data = Vec::new();
        for i in 0..streams[0].len() {
            println!("mix {variant} {i} {}", data.len());
            mix(i, variant, streams.each_ref().map(|a| &a[i]), &mut data);
        }
        fs::write(dir.join(format!("mix{variant}.dts")), data).unwrap();
    }
}
