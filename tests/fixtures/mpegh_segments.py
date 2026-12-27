# SPDX-License-Identifier: Apache-2.0
"""Dependent metadata fragments and their explicit completion-AU equivalents."""
from . import mpegh_hoa as hoa, mpegh_oam as oam
from .mpegh_fd import align, bits
from .mpegh_history import BOUNDARIES, HISTORY


def unit(index, payload, flags, *, pairs=1, preroll=False):
    # Preserve each CPE's arithmetic history while moving the unaligned
    # extension boundary. Only single-byte fragments use the default size.
    audio = bits(bytes.fromhex(HISTORY[index][0]))
    data = oam.extension(payload, segment=flags, use_default=bool(payload and len(payload) == 1))
    body = data + audio[1:BOUNDARIES[index][2]] * pairs
    prefix = ''
    if preroll:
        prefix = '0' if index else oam.roll(align('10' + body))
    return align(audio[0] + prefix + body)


def objects(*, preroll=False):
    """Two targets per object. Update both at AU 3, then reuse the new schedule."""
    config = oam.config(sequence='P', step=512, fragmented=True, default=1, preroll=preroll)
    first, change = oam.metadata(512)

    def au(i, data, flags=''):
        return unit(i, data, flags, preroll=preroll)

    split = [au(0, first, '11'), au(1, change[:1], '10'), au(2, change[1:2], '00'),
             au(3, change[2:], '01'), au(4, None)]
    plain = [split[0], au(1, None), au(2, b''), au(3, change, '11'), split[4]]
    return config, split, plain


def field(*, preroll=False):
    """Four fixed transports. Hold the terminal exponents, then update at AU 2."""
    config = hoa.config(sequence='PP', fragmented=True, default=1, preroll=preroll)
    first = hoa.metadata(hoa.START, *hoa.FIRST)
    change = hoa.metadata(None, *hoa.SECOND)
    hold = hoa.metadata(None, (0,) * 4, (False,) * 4)

    def au(i, data, flags='11'):
        return unit(i, data, flags, pairs=2, preroll=preroll)

    split = [au(0, first), au(1, change[:1], '10'), au(2, change[1:], '01'), au(3, hold)]
    plain = [split[0], au(1, hold), au(2, change), split[3]]
    return config, split, plain


def variable_field(*, preroll=False):
    """A vector hands ACN 3 to an ambient slot and takes it back on completion."""
    from .mpegh_hoa_vectors import handoff_metadata
    field, metadata = handoff_metadata()
    config = hoa.config(hoa=field.descriptor(), sequence=field.sequence, level=13,
                        reference=2, preroll=preroll, fragmented=True)

    def au(payload, flags='11', independent=False):
        prefix = '0' if preroll else ''
        if preroll and independent:
            prefix = oam.roll(field.unit(True, metadata[0], prefix='0', segment='11'))
        return field.unit(independent, payload, prefix=prefix, segment=flags)

    plain = [au(data, independent=i == 0) for i, data in enumerate(metadata)]
    leave = metadata[3]
    split = [*plain[:2], au(leave[:1], '10'), au(leave[1:], '01'), plain[4]]
    return config, split, plain
