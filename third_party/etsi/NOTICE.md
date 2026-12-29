# ETSI table inputs

The SDK lists its table inputs in `share/OpenObjectAudio/licenses/manifest.json`.
For the standalone stream tools, see `share/OOAStreams/dependencies.json`.
Both records identify the specification, source, input digest and generated
table digests. The tools also retain individual DTS and AC-4 receipts in
`share/OOAStreams/<component>/` for the enabled decoders.

- `etsi` — ETSI TS 103 420 V1.2.1 (2018-10), Annex A.1 and clause 7.4.
  The JOC Huffman tables and QWIN prototype coefficients are derived from
  `ts_103420_tables.c`. © ETSI 2018 and © European Broadcasting Union 2018.
- `eac3-aht` — ETSI TS 102 366 V1.4.1 (2017-09), Annex E, Tables E.3.1
  through E.3.7. The optional adaptive hybrid transform vectors are extracted
  from the local standard. © ETSI 2017 and © European Broadcasting Union 2017.
- `isf` — ETSI TS 103 190-2 V1.2.1 (2018-02), clause 5.10.3 and Annex A.2.1.
  The ISF rendering matrices come from `ts_103190_tables_part2.c`. © ETSI 2018.
  The renderer also uses these AC-4 matrices for ISF components in E-AC-3
  and TrueHD object scenes.
- `dts-core` — ETSI TS 102 114 V1.6.1 (2019-08), Core and Express.
  © ETSI 2019 and © European Broadcasting Union 2019.
  The corrections to Huffman tables D65 and D129 follow
  [ETSI TS 102 114 V1.2.1](https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.02.01_60/ts_102114v010201p.pdf#page=2)
  (2002-12), tables D.65 (p. 76) and D.129 (p. 97).
  © European Telecommunications Standards Institute 2002 and
  © European Broadcasting Union 2002.
  The optional `vq` entry records separately measured ADPCM, high-frequency
  VQ and 64× LFE responses to synthetic inputs. The reference measurement
  recipe uses [dcadec 0.2.0](https://github.com/foo86/dcadec/tree/v0.2.0)
  ([LGPL-2.1-or-later](https://github.com/foo86/dcadec/blob/v0.2.0/COPYING.LGPLv2.1)).
  `dts-core/vq-measurement-source.json` identifies that reference decoder.
  The SDK consumes the response data. The reference decoder runs separately
  when regenerating them. The rights to the measured data require separate review.
- `dts-ace` — ETSI TS 103 491 V1.2.1 (2019-05), chapter 10.
  © ETSI 2019 and © European Broadcasting Union 2019.
- `ac4-asf` and `ac4-ajoc` — ETSI TS 103 190-1 V1.4.1 (2025-07),
  ASF codebooks, noise, QWIN and decorrelator coefficients.
  © ETSI 2025 and © European Broadcasting Union 2025.
  A-JOC also uses the matrix codebooks from
  [ETSI TS 103 190-2 V1.3.1](https://www.etsi.org/deliver/etsi_ts/103100_103199/10319002/01.03.01_60/ts_10319002v010301p.pdf#page=2)
  (2025-07). © ETSI 2025 and © European Broadcasting Union 2025.

The respective rights holders retain their rights in these materials.
OpenObjectAudio's Apache-2.0 licence covers its own code. Refer to the
[ETSI IPR Policy](https://portal.etsi.org/directives/54_ETSI_directives_dec_2026.pdf#page=53),
Annex 6, clauses 9.2 and 15(14), for the scope of software copyright licences,
the contributor exception and the separate treatment of patents.
