// SPDX-License-Identifier: Apache-2.0
// Standalone test encoder. Input is interleaved signed PCM in little-endian
// i32 containers. Every 38 access units the objects swap front speakers.
use hz_meta::oamd::{Block, Gain, Object, ObjectAudioMetadata, Position, Ramp, Render};
use hz_mlp::{Config, Encoder, SampleBits};
use std::io::{self, Read, Write};

fn metadata(channels: usize, swap: bool) -> Vec<u8> {
    let objects = (0..channels)
        .map(|column| Object {
            active: true,
            gain: Gain::Unity,
            render: (column > 0).then_some(Render {
                position: Position {
                    x: if (column % 2 == 1) ^ swap { 0 } else { 62 },
                    y: 0,
                    z: 0,
                },
                snap: true,
                ..Render::default()
            }),
        })
        .collect();
    ObjectAudioMetadata {
        lfe: true,
        blocks: vec![Block {
            offset: 0,
            ramp: Ramp::None,
            objects,
        }],
    }
    .write()
    .unwrap()
}

fn main() {
    let mut args = std::env::args().skip(1);
    let channels = args.next().unwrap().parse().unwrap();
    let offset = args.next().unwrap().parse().unwrap();
    let sample_rate = args.next().map_or(48_000, |s| s.parse().unwrap());
    let bits = match args.next().as_deref() {
        Some("16") => SampleBits::Sixteen,
        Some("24") | None => SampleBits::TwentyFour,
        _ => panic!("expected 16 or 24 input bits"),
    };
    let mut encoder = Encoder::new(Config {
        channels,
        sample_rate,
        bits,
    })
    .unwrap();
    let mut data = Vec::new();
    io::stdin().read_to_end(&mut data).unwrap();
    let samples: Vec<i32> = data
        .chunks_exact(4)
        .map(|v| i32::from_le_bytes(v.try_into().unwrap()))
        .collect();
    let mut output = io::stdout().lock();
    let mut blocks = samples.chunks_exact(encoder.frame_size() * channels);
    for (au, block) in blocks.by_ref().enumerate() {
        if au % 38 == 0 {
            encoder.set_evolution_at(11, &metadata(channels, au % 76 != 0), offset);
        }
        output.write_all(&encoder.push(block)).unwrap();
    }
    output
        .write_all(&encoder.finish(blocks.remainder()))
        .unwrap();
}
