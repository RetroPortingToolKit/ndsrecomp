"""Title data, original-cartridge preparation and the shared bank plan."""
from __future__ import annotations

import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
from .platform_core import read_manifest
from .cartridge import (executable_images, extract_overlay, write_bytes_if_changed, write_overlay_config,
                        write_seed_config, write_text_if_changed)


def read_toml(path):
    if sys.version_info < (3, 11):  # Ubuntu 22.04 release image
        import tomli
        return tomli.loads(path.read_text(encoding='utf-8-sig'))
    return read_manifest(path, format='toml')


def load(path):
    path = Path(path).resolve()
    data = read_toml(path)
    game = data['game']
    if game.get('kind', 'cartridge') not in {'cartridge', 'firmware'}:
        raise ValueError('Unknown title input kind')
    if not re.fullmatch('[0-9a-f]{40}', game.get('sha1', '')):
        raise ValueError('Title data must identify the original image by SHA-1')
    if data.get('execution', {}).get('arm9', 'function-native') not in {'function-native', 'jit'}:
        raise ValueError('execution.arm9 must be function-native or jit')
    return path, data


def relative(root, value):
    value = Path(value)
    if value.is_absolute() or '..' in value.parts:
        raise ValueError(f'Title data path must remain inside its repository: {value}')
    path = (root / value).resolve()
    path.relative_to(root.resolve())
    return path


def verify_image_digest(binary, expected, label):
    if expected is None:
        return
    if not isinstance(expected, str) or not re.fullmatch('[0-9a-f]{64}', expected):
        raise ValueError(f'Invalid original-image SHA-256 for {label}')
    if hashlib.sha256(binary).hexdigest() != expected:
        raise ValueError(f'Original-image recipe identity mismatch for {label}')


def launcher_header(manifest, output, profile='quick'):
    path, data = load(manifest)
    game, display, ui = data['game'], data.get('display', {}), data.get('launcher', {})
    adaptive = display.get('adaptive_capability', 'none')
    if adaptive not in {'none', 'top', 'bottom', 'both'}:
        raise ValueError('Unsupported adaptive screen declaration')
    renderer=data.get('build',{}).get('renderer','OPENGL')
    # What Mods starts with for this title; the player's own choice is kept.
    modes = ('adaptive','fixed-4-3','fixed-3-2','fixed-5-3','fixed-16-9','fixed-2-1','fixed-21-9','fixed-32-9')
    if ui.get('widescreen_mode','adaptive') not in modes:
        raise ValueError('widescreen_mode must be one of ' + ', '.join(modes))
    strings = dict(WIDESCREEN_MODE=ui.get('widescreen_mode','adaptive'), SINGLE_SCREEN_DESCRIPTION=ui.get('single_screen_description',''), NAME=game['name'], WNAME=game['name'], REGION=game.get('region', ''),
                   GAME_ID=game['id'], ROM_SHA256=game['sha256'],
                   PROFILE=ui['profile'], MOD_PREFIX=ui['mod_prefix'],
                   LEGACY_SETTINGS=ui.get('legacy_settings',''), SAVE_PATH=ui.get('save_path',''),
                   LEGACY_INPUTS=ui.get('legacy_inputs',''), FIRMWARE_STATE=ui.get('firmware_state',''),
                   ROM_NAME=game['rom'], ROM_SHA1=game['sha1'],
                   RENDERER='soft' if profile=='lle' else ui.get('renderer', 'compute'), ADAPTIVE=adaptive, WADAPTIVE=adaptive,
                   CONTROLS_NAME=ui.get('controls_name','Camera controls'),
                   CONTROLS_AUTHOR=ui.get('controls_author','ndsrecomp'),
                   CONTROLS_SOURCE=ui.get('controls_source',''), CONTROLS_URL=ui.get('controls_url',''))
    values = dict(SINGLE_SCREEN=bool(data.get('build',{}).get('single_screen')) and profile!='lle', FIRMWARE=game.get('kind') == 'firmware',
                  WIDESCREEN=adaptive != 'none', PRIME_CONTROLS=ui.get('prime_controls', False),
                  WIDESCREEN_MAX_WIDTH=display.get('adaptive_width',684),
                  HD_RENDERING=ui.get('hd_rendering', False),
                  # Stacked SDL presentation has both completed frames even
                  # when the 3D renderer is accelerated. The direct presenters
                  # still own their swaps. Preserve legacy boolean declarations.
                  STACKED_BLEND=ui.get('frame_interpolation') == 'stacked',
                  FRAME_INTERPOLATION=ui.get('frame_interpolation') == 'stacked' or
                      (ui.get('frame_interpolation') is True and renderer not in {'COMPUTE','OPENGL'}),
                  ONLINE=ui.get('online', False), PIP_SWAP=ui.get('pip_swap', True),
                  ONLINE_CHOICE=ui.get('online_choice', False),
                  ONLINE_DEFAULT=ui.get('online_default', True),
                  PIP_LEFT_FIRST=ui.get('pip_left_first', False),
                  SCREEN_LAYOUT=ui.get('screen_layout', 1),
                  INTERNAL_RESOLUTION=ui.get('internal_resolution', 1),
                  TEXTURE_UPSCALE=ui.get('texture_upscale', 1),
                  ANTIALIASING=ui.get('antialiasing', 0))
    values['NATIVE_HOST'] = False  # Execution defaults belong to the runner build.
    for key in ('legacy_settings','save_path','legacy_inputs','firmware_state'):
        if ui.get(key):relative(path.parent,ui[key])
    values['LLE'] = profile=='lle'
    values['NATIVE_GL'] = renderer == 'OPENGL'
    lines = ['// Generated from title data; do not commit.', '#pragma once']
    for key, value in strings.items():
        literal = json.dumps(str(value), ensure_ascii=True)
        if key.startswith('W') and key in {'WNAME', 'WADAPTIVE'}:
            literal = 'L' + literal
        lines.append(f'#define NDS_TITLE_{key} {literal}')
    lines += [f'#define NDS_TITLE_{key} {int(value)}' for key, value in values.items()]
    aliases = ui.get('settings_aliases', {})
    if not isinstance(aliases, dict) or any(
            not isinstance(key, str) or not isinstance(value, str) or
            not re.fullmatch('[a-z][a-z0-9_]*', key) or
            not re.fullmatch('[a-z][a-z0-9_]*', value)
            for key, value in aliases.items()):
        raise ValueError('Settings aliases must map simple saved keys to canonical keys')
    if values['ONLINE_CHOICE'] and not values['ONLINE']:
        raise ValueError('An online choice requires online capability')
    lines.append('#define NDS_TITLE_SETTINGS_ALIASES {' + ', '.join(
        '{'+json.dumps(key)+', '+json.dumps(value)+'}'
        for key, value in sorted(aliases.items())) + '}')
    actions=ui.get('actions',[])
    for device, prefix, macro in [('keyboard','','KEYBOARD'),('gamepad','pad-','GAMEPAD')]:
        rows=[]
        for action in actions:
            if not re.fullmatch('[a-z][a-z0-9-]*',action['id']): raise ValueError('Invalid action identifier')
            fields=[prefix+action['id'],action.get('pad_label',action['label']) if prefix else action['label'],
                    action.get('pad_group',action['group']) if prefix else action['group'],action[device]]
            rows.append('{'+', '.join(json.dumps(v) for v in fields)+'}')
        lines.append(f'#define NDS_TITLE_{macro}_ACTIONS '+'{'+', '.join(rows)+'}')
    output = Path(output); output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text('\n'.join(lines) + '\n', encoding='utf-8')


def bank_plan(manifest, build, profile):
    path, data = load(manifest)
    banks = []
    names = set()
    declared = data['build'].get('banks', []) if data['game'].get('kind') == 'firmware' else data['build']['banks']
    for raw in declared:
        bank = dict(raw)
        name = bank['name']
        if not re.fullmatch('[a-z][a-z0-9_]*', name) or name in names:
            raise ValueError(f'Invalid or duplicate bank name: {name}')
        names.add(name)
        if bank['cpu'] not in {'arm9', 'arm7'} or not 1 <= bank.get('shards', 1) <= 512:
            raise ValueError(f'Invalid CPU or shard count for {name}')
        if bank['role'] not in {'main', 'alias', 'overlay', 'capture'}:
            raise ValueError(f'Unknown bank role for {name}')
        if bank['role'] == 'capture' and 'recipe' not in bank:
            if profile == 'release':
                raise ValueError(f'{name} needs an original-cartridge reconstruction recipe for release')
            print(f'[banks] {name}: no cartridge recipe; execution remains on the counted floor', flush=True)
            continue
        bank.setdefault('shards', 1)
        bank.setdefault('priority', 100)
        banks.append(bank)
    banks.sort(key=lambda b: (b['priority'], b['name']))
    for index, bank in enumerate(banks):
        bank['preceding'] = [b['name'] for b in banks[:index] if b['cpu'] == bank['cpu']]
    return data, banks


def write_arm9_programs(build, name, rom, main, overlays):
    """What the ARM9 can run of a cartridge: its main program and every overlay in its table.

    The function code covers all of it. A title lists banks only for the code that its
    static banks have. The overlays go into a list for the recompiler, because hundreds
    of them do not fit on a command line: configuration and image by turns, beside it.
    """
    inputs = build / 'inputs'; own = inputs / 'cartridge'; own.mkdir(exist_ok=True)
    write_bytes_if_changed(own / 'arm9.bin', main)
    write_seed_config(own / 'arm9.toml', name=f'{name} arm9', program_id='cartridge_arm9',
                      load_address=int(rom.arm9RamAddress), entry_pc=int(rom.arm9EntryAddress),
                      binary=main, coverage_entries=[], cpu='arm9')
    listed = []
    for binary, record in overlays:
        if not binary: continue  # only cleared memory
        image = inputs / 'overlays' / record['file']; config = image.with_suffix('.toml')
        write_overlay_config(config, title=name, program_id='cartridge', overlay_id=record['id'],
                             load_address=int(record['load_address'],0), binary=binary, bss_size=record['bss_size'],
                             static_init_start=int(record['static_init_start'],0),
                             static_init_end=int(record['static_init_end'],0))
        listed += [path.relative_to(inputs).as_posix() + '\n' for path in (config, image)]
    write_text_if_changed(inputs / 'arm9-overlays.txt', ''.join(listed))


def prepare(manifest, rom_path, build, profile):
    path, data = load(manifest)
    image = Path(rom_path).read_bytes()
    digest = hashlib.sha1(image).hexdigest()
    if data['game'].get('kind') == 'firmware':
        if len(image) not in {0x20000, 0x40000} or data['build'].get('banks'):
            raise ValueError('Firmware titles use the runtime loader, without captured banks')
        build = Path(build).resolve()
        (build / 'recomp').mkdir(parents=True, exist_ok=True)
        write_text_if_changed(build / 'bank-plan.json', '[]\n')
        write_text_if_changed(build / 'recomp/registration-order.txt', '')
        write_text_if_changed(build / 'prepared.stamp', digest)
        return
    if digest != data['game']['sha1'] or len(image) != data['game']['rom_size']:
        raise ValueError('The original image does not match this title edition')
    import ndspy.rom
    rom = ndspy.rom.NintendoDSRom(image)
    build = Path(build).resolve(); inputs = build / 'inputs'; inputs.mkdir(parents=True, exist_ok=True)
    pool, addresses = executable_images(rom)
    overlays = inputs / 'overlays'; overlays.mkdir(exist_ok=True)
    overlay_records = {}
    for number, overlay in sorted(rom.loadArm9Overlays().items()):
        binary, record = extract_overlay(number, overlay, overlays)
        pool[f'overlay:{number}'] = binary
        addresses[f'overlay:{number}'] = int(overlay.ramAddress)
        overlay_records[f'overlay:{number}'] = record
    write_arm9_programs(build, data['game']['name'], rom, pool['arm9'],
                        [(pool[key], record) for key, record in overlay_records.items()])
    _, banks = bank_plan(manifest, build, profile)
    changed = False
    for bank in banks:
        name = bank['name']
        if bank['role'] == 'capture':
            if 'recipe' in bank:
                recipe = data['build']['images'][bank['recipe']]
                binary = bytearray(recipe['size'])
                for segment in recipe['segments']:
                    source = pool[segment['source']]
                    verify_image_digest(source, segment.get('source_sha256'), segment['source'])
                    at, offset, size = segment['at'], segment['offset'], segment['size']
                    if min(at, offset, size) < 0 or offset + size > len(source) or at + size > len(binary):
                        raise ValueError(f'Invalid source slice in {name}')
                    binary[at:at+size] = source[offset:offset+size]
                binary = bytes(binary)
        else:
            binary = pool[bank['image']]
        verify_image_digest(binary, bank.get('expected_sha256'), name)
        binary_path = inputs / f'{name}.bin'
        if not binary_path.is_file() or binary_path.read_bytes() != binary:
            binary_path.write_bytes(binary)
            changed = True
        if 'config' in bank:
            config = relative(path.parent, bank['config'])
            spec = read_toml(config)
            if spec.get('identity', {}).get('sha1') != hashlib.sha1(binary).hexdigest():
                raise ValueError(f'Original-image recipe identity mismatch for {name}')
            additional = []
            for seed in bank.get('coverage', []):
                source = json.loads(relative(path.parent, seed['file']).read_text(encoding='utf-8'))
                if source.get('game_sha1') != digest: raise ValueError(f'Coverage identity mismatch for {name}')
                additional += source['entry_points'][seed['key']]
            if additional:
                base = int(spec['program']['load_address'])
                existing = {(int(str(e['addr']),0),e['mode']) for e in spec.get('entry_point',[])}
                text = config.read_text(encoding='utf-8-sig')
                for e in additional:
                    addr=int(str(e['addr']),0);key=(addr,e['mode'])
                    if key in existing or not base<=addr<base+len(binary):continue
                    text += f'\n[[entry_point]]\naddr = 0x{addr:08x}\nmode = {json.dumps(e["mode"])}\nkind = "runtime_observed"\n'
                    existing.add(key)
                config = inputs / f'{name}.toml'
                changed |= write_text_if_changed(config,text)
        else:
            coverage = []
            for seed in bank.get('coverage', []):
                source = json.loads(relative(path.parent, seed['file']).read_text(encoding='utf-8'))
                if source.get('game_sha1', digest) != digest:
                    raise ValueError(f'Coverage identity mismatch for {name}')
                coverage += source.get('entry_points', {})[seed['key']]
            cpu = bank['cpu']; base = bank.get('load_address', addresses.get(bank.get('image'), int(rom.arm9RamAddress if cpu == 'arm9' else rom.arm7RamAddress)))
            for source in bank.get('entry_configs', []):
                spec = read_toml(relative(path.parent, source))
                coverage += spec.get('entry_point', [])
            # Roots are addresses/modes only; each bank derives its immutable
            # expected code from the original executable unit at this address.
            # A historical captured identity is never a build input or a guard.
            coverage = [e for e in coverage if base <= int(str(e['addr']), 0) < base + len(binary)]
            coverage = list({(int(str(e['addr']),0), e['mode']): e for e in coverage}.values())
            entry = bank.get('entry_pc', int(rom.arm9EntryAddress if cpu == 'arm9' else rom.arm7EntryAddress))
            if bank['role'] == 'overlay':
                if cpu != 'arm9' or bank.get('image') not in overlay_records:
                    raise ValueError(f'{name} must name an original ARM9 overlay')
                record = overlay_records[bank['image']]
                config = inputs / f'{name}.toml'
                changed |= write_overlay_config(config, title=data['game']['name'], program_id=name,
                    overlay_id=record['id'], load_address=base, binary=binary,
                    bss_size=record['bss_size'], static_init_start=int(record['static_init_start'],0),
                    static_init_end=int(record['static_init_end'],0), coverage_entries=coverage)
                bank['config_path'] = str(config)
                continue
            if bank['role'] == 'alias':
                if not coverage: raise ValueError(f'Alias {name} has no observed roots')
                entry = min(int(str(e['addr']), 0) for e in coverage)
            config = inputs / f'{name}.toml'
            changed |= write_seed_config(config, name=f"{data['game']['name']} {cpu}", program_id=name,
                              load_address=base, entry_pc=entry, binary=binary, coverage_entries=coverage,
                              cpu=cpu, entry_kind='runtime_observed' if bank['role']=='alias' else 'rom_header')
        bank['config_path'] = str(config)
    changed |= write_text_if_changed(build / 'bank-plan.json',json.dumps(banks, indent=2))
    generated = build / 'recomp'; generated.mkdir(exist_ok=True)
    changed |= write_text_if_changed(generated / 'registration-order.txt',''.join(b['name']+'\n' for b in banks))
    stamp = build / 'prepared.stamp'
    if changed or not stamp.is_file():stamp.write_text(digest, encoding='ascii')


def generate_bank(build, name, recompiler):
    build = Path(build).resolve()
    banks = json.loads((build / 'bank-plan.json').read_text(encoding='utf-8'))
    bank = next(b for b in banks if b['name'] == name)
    out = build / 'recomp'
    argv = [str(recompiler), '--config', bank['config_path'], '--bin', str(build / 'inputs' / (name+'.bin')),
            '--out', '.', '--bank', name, '--shards', str(bank['shards']), '--stable-address-shards',
            '--max-function-bytes', '512', '--validate-live-bytes']
    if bank['role'] in {'main', 'alias'}: argv.append('--coalesce-fallthroughs')
    if bank['role'] == 'capture': argv.append('--prune-preceding-owned')
    for preceding in bank['preceding']:
        argv += ['--preceding-dispatch', preceding+'_dispatch.c']
    subprocess.run(argv, cwd=out, check=True)
    (out / (name+'.stamp')).write_text('generated\n', encoding='ascii')


def cmake_plan(manifest, build, profile, python, driver, rom, output):
    manifest = Path(manifest).resolve(); build = Path(build).resolve()
    _, banks = bank_plan(manifest, build, profile)
    def q(value): return '"'+str(value).replace('\\','/').replace('"','\\"')+'"'
    common = [python, '-B', driver, '--title', manifest, '--build-dir', build, '--profile', profile]
    args = ' '.join(map(q, common + ['--rom', rom, 'prepare']))
    prepare_deps = [manifest, rom, driver, Path(__file__), Path(__file__).with_name('cartridge.py')]
    for bank in banks:
        prepare_deps += [relative(manifest.parent, seed['file']) for seed in bank.get('coverage', [])]
        prepare_deps += [relative(manifest.parent, source) for source in bank.get('entry_configs', [])]
        if 'config' in bank: prepare_deps.append(relative(manifest.parent, bank['config']))
        if 'fixture' in bank: prepare_deps.append(relative(manifest.parent, bank['fixture']))
    lines = [f'add_custom_command(OUTPUT {q(build/"prepared.stamp")} COMMAND {args}',
             '  DEPENDS '+' '.join(map(q,dict.fromkeys(prepare_deps)))+' VERBATIM)',
             f'add_custom_target(nds_prepare DEPENDS {q(build/"prepared.stamp")})']
    stamps=[]
    for bank in banks:
        name=bank['name']; stamp=build/'recomp'/(name+'.stamp');stamps.append(stamp)
        command=' '.join(map(q,common+['--bank',name,'--recompiler','$<TARGET_FILE:nds_recompile>','bank']))
        dependencies=['nds_recompile',q(build/'prepared.stamp')]+[q(build/'recomp'/(n+'.stamp')) for n in bank['preceding']]
        if 'config' in bank: dependencies.append(q(relative(manifest.parent,bank['config'])))
        lines += [f'add_custom_command(OUTPUT {q(stamp)} COMMAND {command}',
                  '  DEPENDS '+' '.join(dependencies)+' VERBATIM)']
    lines.append('add_custom_target(nds_generate_banks DEPENDS '+' '.join(map(q,stamps))+')')
    lines.append('add_dependencies(nds_generate_banks nds_prepare nds_recompile)')
    Path(output).write_text('\n'.join(lines)+'\n',encoding='utf-8')
