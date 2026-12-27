// SPDX-License-Identifier: Apache-2.0
// Standalone Evolution writer using harlettizer's hz-meta 5b3c22e.
use hz_core::bits::BitWriter;
use hz_meta::emdf::{self, Config, OAMD, Payload, Protection};
use hz_meta::oamd::{Block, Gain, Object, ObjectAudioMetadata, Position, Ramp, Render};
use std::io::{self, Write};

fn main() {
    let scale: u32 = std::env::args().nth(1).unwrap().parse().unwrap();
    let mut out = io::stdout().lock();
    for frame in 0..7 {
        let silent = Object {
            active: false,
            gain: Gain::Silent,
            render: None,
        };
        let mut objects = vec![silent; 12];
        objects[0] = Object {
            active: true,
            gain: Gain::Unity,
            render: None,
        };
        for (index, x) in [0, 62].into_iter().enumerate() {
            let position = Position { x, y: 0, z: 0 };
            let slot = (index + frame as usize) % 2 + 1;
            objects[slot] = Object {
                active: true,
                gain: Gain::Unity,
                render: Some(Render {
                    position,
                    snap: true,
                    ..Render::default()
                }),
            };
        }
        let bytes = ObjectAudioMetadata {
            lfe: true,
            blocks: vec![Block {
                offset: 0,
                ramp: Ramp::None,
                objects,
            }],
        }
        .write()
        .unwrap();
        let payload = Payload {
            id: OAMD,
            bytes: &bytes,
            sample_offset: (frame * 3072 % 80) / scale,
            config: Config {
                duration: Some(3072 / scale),
                ..Config::default()
            },
        };
        let mut writer = BitWriter::new();
        emdf::write(&mut writer, &[payload], Protection::TRUEHD);
        let record = writer.finish();
        out.write_all(&(record.len() as u16).to_be_bytes()).unwrap();
        out.write_all(&record).unwrap();
    }
}
