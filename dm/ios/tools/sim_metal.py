#!/usr/bin/env python3
"""Compile stamped NVN MSL sources and simulator-only vertex entry variants.

Device metallibs can load in the simulator without usable argument reflection.
Keep the simulator's libraries separate; never change the Mac or device cache.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

import ios_metal

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'gfx/tools'))
import dmsh_mtlcache

_minimum = next(a.split('=', 1)[1] for a in ios_metal.METAL if a.startswith('-mios-version-min='))
METAL = ['xcrun', '-sdk', 'iphonesimulator', 'metal', '-target', f'air64-apple-ios{_minimum}-simulator'] + [
    a for a in ios_metal.METAL[4:] if not a.startswith('-mios-version-min=')]
METALLIB = ['xcrun', '-sdk', 'iphonesimulator', 'metallib']
RECORD = ' '.join(METAL) + '; ' + ' '.join(METALLIB)


def compile_shader(msl, air, lib):
    subprocess.run([*METAL, msl, '-o', air], check=True)
    subprocess.run([*METALLIB, air, '-o', lib], check=True)


def stamp(directory):
    values = dict(line.split('\t', 1) for line in (directory / 'inputs.tsv').read_text().splitlines()
                  if '\t' in line and not line.startswith('#'))
    if not values.get('game') or not values.get('inputs'):
        raise ValueError(f'Missing game/input stamp in {directory}; rebuild the game shaders')
    return values['game'], values['inputs']


def tile_variant(path):
    return path.stem.endswith(('_bf', '_bv'))


def clamp_vertex_source(source, reflection):
    """Add separate clamp entries while keeping the original clip entries.

    Vertex clamping is exact for constant-depth primitives; interpolation
    across a near/far-plane intersection can differ from hardware clamping.
    The entry/body convention comes from dmsh_build.py's vs_depth.
    """
    variants = []
    entries = {reflection[k] for k in ('entry', 'entry_z', 'entry_layer', 'entry_layer_z') if reflection.get(k)}
    if not entries:
        raise ValueError(f'Vertex shader {reflection.get("key")} has no entry point')
    for entry in sorted(entries):
        match = re.search(rf'\bvertex\s+\w+\s+{re.escape(entry)}\s*\(', source)
        if not match:
            raise ValueError(f'Missing vertex entry {entry} in {reflection.get("key")}')
        start = source.find('{', match.end())
        if start < 0:
            raise ValueError(f'Missing vertex body for {entry}')
        depth = 0
        end = start
        for end in range(start, len(source)):
            depth += source[end] == '{'
            depth -= source[end] == '}'
            if not depth:
                break
        fn = source[match.start():end + 1]
        if depth or 'return out;' not in fn or 'out.gl_Position' not in fn:
            raise ValueError(f'Cannot derive a simulator depth-clamp entry for {entry}')
        fn = re.sub(rf'\b{re.escape(entry)}\s*\(', entry + '_sim_clamp(', fn, count=1)
        fn = fn.replace('return out;',
                        '{ if (out.gl_Position.w > 0.0f) out.gl_Position.z = '
                        'clamp(out.gl_Position.z, 0.0f, out.gl_Position.w); return out; }')
        variants.append(fn)
    return source + '\n' + '\n'.join(variants) + '\n'


def shader_inputs(mac, device, output):
    if len({mac, device, output}) != 3 or not mac.name.startswith('b-') or mac.name != device.name or mac.name != output.name:
        raise ValueError('Use three separate directories for the same b-<chain>: Mac, device and simulator')
    if stamp(mac) != stamp(device):
        raise ValueError('Mac and device shader inputs differ; rebuild the game shaders')
    metadata = {}
    for path in sorted(device.glob('*.json')):
        if tile_variant(path):
            continue  # Apple tile-read specializations are not used on the simulator.
        value = json.loads(path.read_text())
        original = json.loads((mac / path.name).read_text())
        if value.get('chain') != device.name[2:] or {k: v for k, v in value.items() if k != 'chain_metal'} != {
                k: v for k, v in original.items() if k != 'chain_metal'}:
            raise ValueError(f'Mismatched shader reflection: {path.name}; rebuild the game shaders')
        metadata[path.stem] = value
    libraries = [p for p in sorted(device.glob('*.metallib')) if not tile_variant(p)]
    if not any(p.stem.endswith('_b') for p in libraries):
        raise ValueError(f'No offline NVN libraries in {device}')
    for lib in libraries:
        if lib.stem not in metadata or not (mac / (lib.stem + '.metal')).is_file():
            raise ValueError(f'Missing MSL or matching reflection for {lib.name}; rebuild the Mac shaders')
    missing = set(metadata) - {lib.stem for lib in libraries}
    for name in missing:
        if not metadata[name].get('gs_slice'):
            raise ValueError(f'Missing device library for {name}; rebuild the game shaders')
    return libraries, metadata


def build(mac, device, output):
    mac, device, output = (Path(p).resolve() for p in (mac, device, output))
    libraries, metadata = shader_inputs(mac, device, output)
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.sim-metal-', dir=output.parent) as temporary:
        temporary = Path(temporary)
        work, generated = temporary / 'output', temporary / 'source'
        work.mkdir()
        generated.mkdir()
        cache = dmsh_mtlcache.Cache(output.parent / 'cas', {'sim': ('iphonesimulator', RECORD, compile_shader)}, temporary)
        def one(lib):
            source = mac / (lib.stem + '.metal')
            value = metadata[lib.stem]
            if value.get('stage') == 'vs':
                text = clamp_vertex_source(source.read_text(), value)
                source = generated / source.name
                source.write_text(text)
            cache.compile('sim', source, work / lib.name)
        with ThreadPoolExecutor(max_workers=min(6, os.cpu_count() or 1)) as executor:
            list(executor.map(one, libraries))
        for name, value in metadata.items():
            record = dict(value, chain_metal=RECORD)
            if value.get('stage') == 'vs':
                record['sim_depth_clamp'] = 'vertex'
            (work / (name + '.json')).write_text(json.dumps(record) + '\n')
        shutil.copyfile(device / 'inputs.tsv', work / 'inputs.tsv')
        output.mkdir(exist_ok=True)
        # Publish only after every compile succeeds. A failed compile never
        # replaces the existing simulator resource set or its stamp.
        names = {p.name for p in work.iterdir()}
        for pattern in ('*.metallib', '*.json'):
            for old in output.glob(pattern):
                if old.name not in names:
                    old.unlink()
        for name in sorted(names - {'inputs.tsv'}):
            os.replace(work / name, output / name)
        os.replace(work / 'inputs.tsv', output / 'inputs.tsv')
    print(f'Simulator NVN: {len(libraries)} libraries; {cache.summary()}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mac', help='Mac shader b-<chain> directory (with .metal sources)')
    parser.add_argument('device', help='iPhoneOS shader b-<chain> directory')
    parser.add_argument('output', help='Separate simulator b-<chain> directory')
    args = parser.parse_args()
    try:
        build(args.mac, args.device, args.output)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        raise SystemExit(f'[RED] Simulator shaders: {error}') from None
