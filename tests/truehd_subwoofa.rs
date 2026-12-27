// SPDX-License-Identifier: Apache-2.0
// Standalone driver for a local Subwoofa checkout. One little-endian i32
// per sample, interleaved in the order of the FBA speaker groups.
use std::io::{self, Read, Write};
use sw_codec_truehd::{Config, Downmix, Encoder};
use sw_core::Effort;

fn main() {
    let mut args = std::env::args().skip(1);
    let sample_rate = args.next().unwrap().parse().unwrap();
    let channels = args.next().unwrap().parse().unwrap();
    let dest = args.next().unwrap().parse().unwrap();
    let mut encoder = Encoder::new(Config {
        sample_rate,
        channels,
        chanmap: if channels == 6 { 0x0f } else { 0x4f },
        restart_interval: 16,
        decorrelate: true,
        effort: Effort::Best,
        mlp: None,
        downmix: (dest != 0).then(|| Downmix {
            lo: [0, 0, 6144, -1024, 8192, 0, 0, 0][..channels].to_vec(),
            ro: [0, 0, 5632, 2048, 0, 9216, 0, 0][..channels].to_vec(),
            fold: 10240,
            dest,
        }),
    })
    .unwrap();
    let mut data = Vec::new();
    io::stdin().read_to_end(&mut data).unwrap();
    let frames = encoder.interval_samples();
    let mut output = io::stdout().lock();
    let mut intervals = data.chunks(frames * channels * 4).peekable();
    while let Some(chunk) = intervals.next() {
        let mut planes = vec![vec![0; frames]; channels];
        for (i, word) in chunk.chunks_exact(4).enumerate() {
            planes[i % channels][i / channels] = i32::from_le_bytes(word.try_into().unwrap());
        }
        let valid = chunk.len() / (channels * 4);
        let bytes = encoder.encode_interval(&planes, valid, intervals.peek().is_none());
        output.write_all(&bytes).unwrap();
    }
    assert_eq!(encoder.downmix_overflows, 0);
}
