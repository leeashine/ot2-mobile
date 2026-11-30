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


# These slots belong to separate Metal namespaces, but vertex buffers 13+
# also serve replay helpers and vertex streams. Keep the original argument
# ID as the direct slot so the simulator needs no different NVN reflection.
DIRECT_SUFFIX = '_sim_direct'


def direct_binding_source(source, reflection):
    """Return additional ordinary Metal entry points for a fixed-slot shader.

    The input is the stamped, generated MSL, not arbitrary shader source.
    Match every member against its reflection and transform only entries
    whose descriptor is used by member access. An unsupported shader keeps
    its original argument-buffer entries; no resource index is guessed.
    """
    stage = reflection.get('stage')
    bindings = reflection.get('bindings')
    if (stage not in ('vs', 'ps') or reflection.get('route') != 'B' or
            not bindings or reflection.get('entry_tf') or reflection.get('entry_layer')):
        return None
    desc = re.search(r'\bstruct\s+spvDescriptorSetBuffer0\s*\{([^{}]*)\};', source)
    if not desc:
        return None
    members = {}
    for line in desc.group(1).splitlines():
        if not line.strip():
            continue
        member = re.fullmatch(r'\s*(.+?)\s+(\w+)\s*\[\[id\((\d+)\)\]\];\s*', line)
        if not member:
            return None
        typ, name, aid = member.groups()
        aid = int(aid)
        if aid in members:
            return None
        members[aid] = (typ.strip(), name)
    if len(members) != len(bindings):
        return None
    args, replacements, occupied = [], {}, set()
    for binding in bindings:
        aid, name, typ = (binding.get(k) for k in ('arg_id', 'msl_name', 'msl_type'))
        kind = binding.get('kind')
        if type(aid) is not int or members.get(aid) != (typ, name) or name in replacements:
            return None
        if kind in ('cbuf', 'c1') and re.fullmatch(r'constant \w+\s*\*', typ) and 0 <= aid < 13:
            namespace = 'buffer'
        elif kind in ('samp', 'samp_tex') and typ == 'sampler' and 0 <= aid < 16:
            namespace = 'sampler'
        elif (kind == 'tex' and 0 <= aid < 16 and
              re.fullmatch(r'(?:texture(?:1d|2d|3d|cube)(?:_array)?|depth(?:2d|cube)(?:_array)?)'
                           r'<(?:float|half|int|uint)(?:,\s*access::(?:sample|read))?>', typ)):
            namespace = 'texture'
        else:
            return None
        if (namespace, aid) in occupied:
            return None
        occupied.add((namespace, aid))
        param = f'dm_sim_arg_{aid}'
        if re.search(rf'\b{param}\b', source):
            return None
        replacements[name] = param
        args.append(f'{typ} {param} [[{namespace}({aid})]]')

    entries = {reflection[k] for k in ('entry', 'entry_z', 'entry_u', 'entry_m') if reflection.get(k)}
    if stage == 'vs':
        entries |= {name + '_sim_clamp' for name in entries}
    if not entries:
        return None
    variants = []
    qualifier = 'vertex' if stage == 'vs' else 'fragment'
    for entry in sorted(entries):
        found = list(re.finditer(rf'\b{qualifier}\s+\w+\s+{re.escape(entry)}\s*\(', source))
        if len(found) != 1:
            return None
        start = source.find('{', found[0].end())
        if start < 0:
            return None
        depth = 0
        for end in range(start, len(source)):
            depth += source[end] == '{'
            depth -= source[end] == '}'
            if not depth:
                break
        if depth:
            return None
        head = source[found[0].start():start]
        formal = list(re.finditer(r'\bconstant\s+spvDescriptorSetBuffer0\s*&\s*(\w+)\s*'
                                  r'\[\[buffer\(0\)\]\]', head))
        if len(formal) != 1:
            return None
        param = formal[0].group(1)
        other = head[:formal[0].start()] + head[formal[0].end():]
        for kind, slot in re.findall(r'\[\[(buffer|texture|sampler)\((\d+)\)\]\]', other):
            if (kind, int(slot)) in occupied:
                return None
        head = head[:formal[0].start()] + ', '.join(args) + head[formal[0].end():]
        head = re.sub(rf'\b{re.escape(entry)}\s*\(', entry + DIRECT_SUFFIX + '(', head, count=1)
        body = source[start:end + 1]
        uses = re.compile(rf'\b{re.escape(param)}\s*\.\s*(\w+)\b')
        if any(name not in replacements for name in uses.findall(body)):
            return None
        body = uses.sub(lambda m: replacements[m.group(1)], body)
        if re.search(rf'\b{re.escape(param)}\b', body):
            return None  # e.g. passing the whole argument buffer to a helper
        variants.append(head + body)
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
            text = source.read_text()
            if value.get('stage') == 'vs':
                text = clamp_vertex_source(text, value)
            direct = direct_binding_source(text, value)
            if direct is not None or value.get('stage') == 'vs':
                source = generated / source.name
                source.write_text(direct if direct is not None else text)
            cache.compile('sim', source, work / lib.name)
            return lib.stem if direct is not None else None
        with ThreadPoolExecutor(max_workers=min(6, os.cpu_count() or 1)) as executor:
            direct = set(executor.map(one, libraries)) - {None}
        for name, value in metadata.items():
            record = dict(value, chain_metal=RECORD)
            if value.get('stage') == 'vs':
                record['sim_depth_clamp'] = 'vertex'
            if name in direct:
                record['sim_direct_bindings'] = 1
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
    print(f'Simulator NVN: {len(libraries)} libraries, {len(direct)} with direct bindings; {cache.summary()}')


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
