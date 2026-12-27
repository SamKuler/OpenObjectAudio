// SPDX-License-Identifier: Apache-2.0
// Offline OxideAV Core codec and bit ranges for joint-coding comparisons.
// Compile separately against oxideav-dts b37b11b (MIT).
use oxideav_dts as dts;
use std::io::{self, Read, Write};

// Table 5-28 interleaves side information by field. Locate the original
// codes through the encoder's companion parser so the caller can place
// the same channel in a different set without re-quantizing any samples.
fn inspect(frame: &[u8], residual: bool, out: &mut dyn Write) {
    let (head, header) = dts::decode_audio_coding_header_at(frame, 104, false).unwrap();
    assert_eq!((head.n_subframes, head.n_pchs), (1, 2));
    let params = &head.channel_params;
    let (side, side_length) =
        dts::decode_primary_side_info_at(frame, 104 + header, params).unwrap();
    let mut offset = 104 + header + 5;
    let mut lens = Vec::<usize>::new();
    macro_rules! section {
        ($body:expr) => {{
            let before = offset;
            $body;
            lens.push(offset - before);
        }};
    }
    for p in params {
        section!(offset += p.n_subs);
    }
    for channel in &side.channels {
        section!(offset += 12 * channel.pvq_index.iter().flatten().count());
    }
    for p in params {
        section!(for _ in 0..p.n_vqsub {
            offset += dts::decode_abits_at(frame, offset, p.abits_codebook)
                .unwrap()
                .1;
        });
    }
    for (p, row) in params.iter().zip(&side.channels) {
        section!(for &a in &row.abits {
            if a != 0 {
                offset += dts::decode_tmode_at(frame, offset, p.tmode_codebook)
                    .unwrap()
                    .1;
            }
        });
    }
    for (p, row) in params.iter().zip(&side.channels) {
        let mut sum = 0;
        section!(for s in row.scales.iter().flatten() {
            if *s == 0 {
                continue;
            }
            let (_, next, n) =
                dts::decode_scales_at(frame, offset, p.scales_codebook, sum).unwrap();
            offset += n;
            sum = next;
        });
    }
    assert_eq!(offset, 104 + header + side_length);
    assert_eq!(head.joinx[0], 0);
    assert!(head.joinx[1] <= 1);
    let bands = head.n_subs();
    // Only channel 1 can have a JOIN_SHUFF and JOIN_SCALES tail.
    lens.push(0);
    section!(
        offset +=
            dts::decode_primary_side_info_tail_at(frame, offset, &head.joinx, &bands, false, false)
                .unwrap()
                .1
    );
    if residual {
        // Obtain the values before inverse prediction. The fixture has
        // exactly one subframe with two full subsubframes, no LFE.
        let mut channels = side.channels;
        for ch in &mut channels {
            ch.pmode.fill(0);
        }
        let starts = head.n_vqsub();
        let (indices, n) = dts::scan_hf_vq_indices_at(frame, offset, &starts, &bands).unwrap();
        let hf = dts::HfVqCodebook::builtin();
        let (data, _) = dts::decode_audio_data_subframe_vq_at(
            frame,
            offset + n,
            &channels,
            |ch, a| head.sel(ch, a),
            |ch, a| head.adj(ch, a),
            &starts,
            &bands,
            2,
            0,
            dts::StepSizeTable::Lossy,
            false,
            Some(dts::HfVqFill {
                book: &hf,
                indices: &indices,
            }),
            None,
        )
        .unwrap();
        for s in data.iter().flatten().flatten() {
            out.write_all(&s.to_le_bytes()).unwrap();
        }
        return;
    }
    for p in params {
        section!(offset += 10 * (p.n_subs - p.n_vqsub));
    }
    for _ in 0..2 {
        for (ch, row) in side.channels.iter().enumerate() {
            section!(for &a in &row.abits {
                if a == 0 {
                    continue;
                }
                if let Some(book) = dts::AudioHuffCodebook::from_abits_sel(a, head.sel(ch, a)) {
                    for _ in 0..8 {
                        offset += dts::decode_audio_huff_at(frame, offset, book).unwrap().1;
                    }
                } else if a <= 7 {
                    let radix = dts::QUANT_LEVELS[a as usize] as u32;
                    offset += 2 * (32 - (radix.pow(4) - 1).leading_zeros()) as usize;
                } else {
                    offset += 8 * (a as usize - 3);
                }
            });
        }
    }
    writeln!(out, "{lens:?}").unwrap();
}

fn main() {
    let mut bytes = Vec::new();
    io::stdin().read_to_end(&mut bytes).unwrap();
    let args: Vec<_> = std::env::args().collect();
    let mut out = io::BufWriter::new(io::stdout().lock());
    match args[1].as_str() {
        "encode" => {
            let rate = args[2].parse().unwrap();
            let bitrate = args[3].parse().unwrap();
            let filts = args[4].parse().unwrap();
            let joint = (args[5] != "off").then(|| args[5].parse().unwrap());
            let channels = args.get(7).map_or(2, |s| s.parse().unwrap());
            let mut cfg = dts::EncoderConfig::new(rate, channels)
                .unwrap()
                .with_bit_rate(bitrate)
                .unwrap()
                .with_filter(dts::FilterBankSelection::from_filts(filts))
                .with_joint_intensity_start(joint);
            if args[6] == "huff" {
                cfg = cfg.with_huffman_scales(dts::HuffmanScales::WhenCheaper);
            }
            let mut codec = dts::CoreEncoder::new(cfg).unwrap();
            let mut pcm = vec![Vec::new(); channels];
            for (i, s) in bytes.chunks_exact(4).enumerate() {
                pcm[i % channels]
                    .push(i32::from_le_bytes(s.try_into().unwrap()) as f64 / 2147483648.);
            }
            let inputs: Vec<_> = pcm.iter().map(Vec::as_slice).collect();
            let mut frames = codec.push(&inputs).unwrap();
            frames.extend(codec.flush());
            for f in frames {
                out.write_all(&f).unwrap();
            }
        }
        "decode" => {
            let channels = args.get(2).map_or(2, |s| s.parse().unwrap());
            let mut decoder = dts::CoreStreamDecoder::new(channels);
            for item in dts::iter_frames(&bytes) {
                let f = item.unwrap();
                let pcm = decoder.decode_frame(f.data, &f.header).unwrap();
                for k in 0..512 {
                    for p in &pcm {
                        out.write_all(&p[k].to_le_bytes()).unwrap();
                    }
                }
            }
        }
        "books" => {
            let adpcm = dts::AdpcmVqCodebook::builtin();
            let hf = dts::HfVqCodebook::builtin();
            for i in 0..dts::ADPCM_VQ_BOOK_SIZE {
                for v in adpcm.coefficients(i as u16) {
                    out.write_all(&v.to_le_bytes()).unwrap();
                }
            }
            for i in 0..dts::HFREQ_VQ_BOOK_SIZE {
                for v in hf.vector(i as u16) {
                    out.write_all(&v.to_le_bytes()).unwrap();
                }
            }
        }
        "ranges" | "residual" => {
            for item in dts::iter_frames(&bytes) {
                inspect(item.unwrap().data, args[1] == "residual", &mut out);
            }
        }
        _ => panic!("expected encode, decode, ranges, residual or books"),
    }
}
