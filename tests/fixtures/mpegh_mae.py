# SPDX-License-Identifier: Apache-2.0
"""Self-authored MPEG-H main-stream MAE scenes."""
from .mpegh_bed import config
from .mpegh_fd import align, bits


def group(identifier, signals, *, contiguous=False, on=True, minimum=53, position=False):
    # Explicit lists may differ from the slot order. A contiguous list
    # codes just the first member after the count.
    data = f'{identifier:07b}1{on:01b}{position:01b}'
    if position:
        data += '0001010' '0001100' '00101' '00110' '1011' '1101'
    data += f'1{minimum:06b}01000{len(signals)-1:07b}{contiguous:01b}'
    return data + ''.join(f'{i:07b}' for i in (signals[:1] if contiguous else signals))


def preset(identifier, target, *, on=True, gain=None, locked=False, position=False, lock_position=True):
    # One base condition. Author gain is an unsigned 8-bit code, including zero.
    data = f'{identifier:05b}00000' '0000' + f'{target:07b}{on:01b}'
    if on:
        data += str(int(locked)) + ('0' if gain is None else f'1{gain:08b}')
        data += str(int(lock_position)) + ('1' '10001010' '011110' '1101' if position else '0')
    return data


def compensation(levels=(), default=None, *presets):
    """MAE dataset 9, in group and preset directory order."""
    data = '1' + ''.join(f'{q:08b}' for q in levels) if levels else '0'
    for params in (default, *presets):
        if params is None:
            data += '0'
        else:
            mask, limits = params
            data += '1' + mask + ('0' if limits is None else f'1{limits[0]:04b}{limits[1]:04b}')
    return align(data)


def scene(groups, presets=(), *, scene_id=13, maximum=1, switches=(), extension='', loudness=None):
    data = '1' + ('0' if scene_id is None else f'1{scene_id:08b}')
    data += f'{len(groups):07b}' + ''.join(groups)
    data += f'{len(switches):05b}' + ''.join(switches)
    data += f'{len(presets):05b}' + ''.join(presets)
    datasets = [(8, align(extension))] if extension else []
    if loudness is not None:
        datasets.append((9, loudness))
    data += f'{len(datasets):04b}'
    for kind, payload in datasets:
        data += f'{kind:04b}{len(payload):016b}' + bits(payload)
    return align(data + f'{maximum:07b}')


def status(identifier, *, on=True, gain=64, position=None, wire=None):
    """One ei_GroupInteractivityStatus, with the transmitted integer codes."""
    data = f'{identifier:07b}{on:01b}' + ('0' if wire is None else f'1{wire:016b}')
    if on:
        data += '0' if position is None else '1' + ''.join(f'{x:0{width}b}' for x, width in zip(position, (8, 6, 4)))
        data += '0' if gain is None else f'1{gain:07b}'
    return data


def interaction(*groups, preset=None, signature=b'', zoom=False):
    data = f'{len(signature):08b}' + ('00000011' + bits(signature) if signature else '')
    data += f'{int(preset is not None)}{len(groups):07b}' + ('' if preset is None else f'{preset:05b}')
    return align(data + ''.join(groups) + ('1' + '0'*39 if zoom else '0'))


BED = group(48, (1, 0))
STEREO = scene([BED], [preset(9, 48, on=False), preset(7, 48, gain=203, locked=True)])


# Switch 7 owns two complete signal groups. Its default is the bed.
# Dataset 8 marks the first condition as a group reference and the second
# as a switch reference. Preset 7 leaves the member and gain adjustable.
OBJECTS = group(77, (2, 3), contiguous=True)
SWITCH = '00111' '11' '00001' '0110000' '1001101' '0110000'
MIXED = scene([BED, OBJECTS], [preset(9, 77, gain=203, locked=True), preset(7, 7, gain=185)],
              maximum=3, switches=[SWITCH], extension='00' '110')

# Base condition raises the front pair by 6 dB. Matrix 9 replaces
# that condition with a 3.5 dB cut on the four remaining signals.
def surround(loudness=None):
    return scene([group(77, (5, 3, 2, 4)), BED], [preset(7, 48, gain=203)], maximum=5, loudness=loudness,
                 extension='01' '00001' '0001001' '0000' '0' '1001101' '1' '01' '10111000' '10')


SURROUND = surround()


def embedded(payload=STEREO, *, preroll=False):
    # A stereo CPE config uses 55 bits before the extension flag.
    # AudioPreRoll adds a 12-bit element descriptor.
    header = bits(config(2, sequence='P', preroll=preroll))[:55 + 12*preroll]
    length = len(payload)
    size = f'{length:04b}' if length < 15 else f'1111{length-15:08b}'
    return align(header + '1' '00' '0011' + size + bits(payload))
