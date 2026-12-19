#!/usr/bin/env python3
"""Record and verify local corpus provenance and bytes; perform no downloads."""
from __future__ import annotations

import argparse
import hashlib
import json
import math
from pathlib import Path
import sys


class ManifestError(ValueError):
    pass


# Optional record of how an asset was produced or captured. Every field is the
# registrant's statement; the tools compare bytes, not these claims.
CAPTURE_FIELDS = ('tool', 'track', 'layout', 'delay_frames', 'gain_db')


def validate_capture(capture: object) -> None:
    if not isinstance(capture, dict) or not capture:
        raise ManifestError('capture must be a nonempty object')
    unknown = set(capture) - set(CAPTURE_FIELDS)
    if unknown:
        raise ManifestError(f'unknown capture fields: {", ".join(sorted(unknown))}')
    for key in ('tool', 'layout'):
        if key in capture and (not isinstance(capture[key], str) or not capture[key].strip()):
            raise ManifestError(f'capture {key} must be a nonempty string')
    if 'track' in capture and (type(capture['track']) is not int or capture['track'] < 0):
        raise ManifestError('capture track must be a nonnegative integer')
    if 'delay_frames' in capture and type(capture['delay_frames']) is not int:
        raise ManifestError('capture delay_frames must be an integer')
    gain = capture.get('gain_db', 0.0)
    if isinstance(gain, bool) or not isinstance(gain, (int, float)) or not math.isfinite(gain):
        raise ManifestError('capture gain_db must be a finite number')


def fingerprint(path: Path) -> tuple[int, str]:
    digest = hashlib.sha256()
    size = 0
    with path.open('rb') as source:
        while chunk := source.read(1024 * 1024):
            size += len(chunk)
            digest.update(chunk)
    return size, digest.hexdigest()


def local_path(root: Path, relative: str) -> Path:
    path = Path(relative)
    if path.is_absolute():
        raise ManifestError('asset path must be relative to the corpus root')
    resolved = (root / path).resolve()
    if not resolved.is_relative_to(root.resolve()):
        raise ManifestError('asset path escapes the corpus root')
    return resolved


def validate_manifest(document: object) -> list[dict]:
    if not isinstance(document, dict) or type(document.get('schema_version')) is not int or document['schema_version'] != 1:
        raise ManifestError('schema_version must be 1')
    assets = document.get('assets')
    if not isinstance(assets, list) or not assets:
        raise ManifestError('assets must be a nonempty array')
    identifiers = set()
    for asset in assets:
        if not isinstance(asset, dict):
            raise ManifestError('each asset must be an object')
        for field in ('id', 'path', 'source', 'license', 'terms', 'sha256'):
            if not isinstance(asset.get(field), str) or not asset[field].strip():
                raise ManifestError(f'{field} must be a nonempty string')
        if asset['id'] in identifiers:
            raise ManifestError(f'duplicate asset id: {asset["id"]}')
        identifiers.add(asset['id'])
        if asset.get('redistribution') not in ('permitted', 'prohibited', 'unknown'):
            raise ManifestError('redistribution must be permitted, prohibited, or unknown')
        if type(asset.get('size_bytes')) is not int or asset['size_bytes'] < 0:
            raise ManifestError('size_bytes must be a nonnegative integer')
        digest = asset['sha256']
        if len(digest) != 64 or any(char not in '0123456789abcdef' for char in digest):
            raise ManifestError('sha256 must contain 64 lowercase hexadecimal characters')
        purposes = asset.get('purposes')
        if not isinstance(purposes, list) or not purposes or any(not isinstance(purpose, str) or not purpose.strip() for purpose in purposes):
            raise ManifestError('purposes must be a nonempty array of nonempty strings')
        if 'capture' in asset:
            validate_capture(asset['capture'])
    return assets


def verify(document: object, root: Path) -> dict:
    assets = validate_manifest(document)
    paths = [local_path(root, asset['path']) for asset in assets]
    results = []
    for asset, path in zip(assets, paths):
        result = {'id': asset['id'], 'path': asset['path']}
        try:
            size, digest = fingerprint(path)
        except FileNotFoundError:
            result['status'] = 'missing'
        except OSError as error:
            result.update(status='io_error', detail=str(error))
        else:
            mismatches = {}
            for field, actual in (('size_bytes', size), ('sha256', digest)):
                if asset[field] != actual:
                    mismatches[field] = {'expected': asset[field], 'actual': actual}
            result.update(status='mismatch' if mismatches else 'matched')
            if mismatches:
                result['mismatches'] = mismatches
        results.append(result)
    return {'ok': all(result['status'] == 'matched' for result in results), 'assets': results}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    record = commands.add_parser('record', help='emit a manifest for an existing local file')
    record.add_argument('file', type=Path)
    record.add_argument('--root', type=Path, required=True)
    for flag in ('id', 'source', 'license', 'terms'):
        record.add_argument('--' + flag, required=True)
    record.add_argument('--redistribution', choices=('permitted', 'prohibited', 'unknown'), required=True)
    record.add_argument('--purpose', action='append', required=True)
    record.add_argument('--derivation', help='parent asset id/hash, transformation, and tool version')
    record.add_argument('--tool', help='producing encoder, decoder or player, with its version')
    record.add_argument('--track', type=int, help='track or stream index the file was taken from')
    record.add_argument('--layout', help='speaker layout or target output the file holds')
    record.add_argument('--delay-frames', type=int, help='declared start offset in sample frames')
    record.add_argument('--gain-db', type=float, help='declared gain applied by the producing chain')
    check = commands.add_parser('verify', help='check provenance fields and local file hashes')
    check.add_argument('manifest', type=Path)
    check.add_argument('--root', type=Path, required=True)
    args = parser.parse_args(argv)
    try:
        if args.command == 'record':
            path = args.file.resolve()
            root = args.root.resolve()
            try:
                relative = path.relative_to(root).as_posix()
            except ValueError as error:
                raise ManifestError('file must be inside the corpus root') from error
            size, digest = fingerprint(path)
            asset = {'id': args.id, 'path': relative, 'source': args.source,
                     'license': args.license, 'terms': args.terms,
                     'redistribution': args.redistribution, 'size_bytes': size,
                     'sha256': digest, 'purposes': args.purpose}
            if args.derivation:
                asset['derivation'] = args.derivation
            capture = {key: getattr(args, key) for key in CAPTURE_FIELDS if getattr(args, key) is not None}
            if capture:
                asset['capture'] = capture
            output = {'schema_version': 1, 'assets': [asset]}
            validate_manifest(output)
            status = 0
        else:
            document = json.loads(args.manifest.read_text(encoding='utf-8'))
            output = verify(document, args.root)
            status = 0 if output['ok'] else 1
    except (ManifestError, OSError, UnicodeError, json.JSONDecodeError) as error:
        print(json.dumps({'ok': False, 'error': str(error)}, ensure_ascii=False), file=sys.stderr)
        return 2
    print(json.dumps(output, ensure_ascii=False, indent=2))
    return status


if __name__ == '__main__':
    raise SystemExit(main())
