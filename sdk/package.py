"""Build the SDK archive from the same Blood packages as the CLI."""
import hashlib
import json
import os
from pathlib import Path
import platform
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile

SDK = Path(__file__).resolve().parent
ROOT = SDK.parent
BUILD = ROOT / 'build'
DIST = ROOT / 'dist'
NAME = 'Dormer'
MODULE = 'CDormer'
METAL = os.getenv('GPU') == '1'
DARWIN = sys.platform == 'darwin'
ARCH = {'x86_64': 'x86_64', 'amd64': 'x86_64', 'aarch64': 'arm64', 'arm64': 'arm64'}[platform.machine()]
SLICE = f'macos-{ARCH}' if DARWIN else f'linux-{ARCH}'


def build_swift(package, work):
    # Blood 0.0.19 rejects final-link flags when producing a static archive.
    # Transfer the runtime's libraries to the Clang module in a private copy.
    workspace = (ROOT / 'workspace.blood').read_text()
    members = re.search(r'members:\s*(\[[^]]*\])', workspace)
    if not members:
        raise ValueError('Missing workspace members')
    for folder in json.loads(members[1]):
        if not re.fullmatch(r'[A-Za-z0-9_-]+', folder):
            raise ValueError(f'Invalid workspace member {folder!r}')
        shutil.copytree(ROOT / folder, work / folder, ignore=shutil.ignore_patterns('build'))
    shutil.copy2(ROOT / 'workspace.blood', work)
    manifest = work / 'runtime/package.blood'
    text = manifest.read_text()
    links = []
    for field, directive in [('ld_flags', None), ('libs', 'link'), ('frameworks', 'link framework')]:
        match = re.search(rf'^\s*{field}:\s*(\[[^\]]*\])', text, re.MULTILINE)
        if not match:
            raise ValueError(f'Expected {field} in runtime/package.blood')
        if directive:
            links.extend(f'    {directive} "{item}"' for item in json.loads(match[1]) if item != 'dormer_scene')
        text = text[:match.start()] + text[match.end():]
    manifest.write_text(text)

    bundle = package / (MODULE + '.xcframework')
    library = bundle / SLICE / ('lib' + MODULE + '.a')
    headers = library.parent / 'Headers'
    headers.mkdir(parents=True)
    header = headers / 'dormer.h'
    subprocess.run([os.environ.get('BLOOD', str(Path.home() / '.local/bin/blood')), 'build', 'kit.cabi',
                    '--release', '--emit', 'staticlib', '--emit-header', header, '-o', library], cwd=work, check=True)
    # Swift consumers get one self-contained archive, with no Cargo search path.
    # The Rust archive was already stripped before linking the CLI and dylib.
    subprocess.run(['xcrun', 'strip', '-S', '-x', library], check=True)
    combined = work / library.name
    subprocess.run(['xcrun', 'libtool', '-static', '-no_warning_for_no_symbols', '-o', combined, library,
                    ROOT / 'runtime/build/libdormer_scene.a'], check=True)
    combined.replace(library)
    if header.read_bytes() != (BUILD / 'dormer.h').read_bytes():
        raise ValueError('Static and dynamic Blood headers disagree')
    module = [f'module {MODULE} {{', '    header "dormer.h"', '    export *', *links, '}']
    (headers / 'module.modulemap').write_text('\n'.join(module) + '\n')
    info = dict(CFBundlePackageType='XFWK', XCFrameworkFormatVersion='1.0', AvailableLibraries=[
        dict(LibraryIdentifier=SLICE, LibraryPath=library.name, HeadersPath='Headers',
             SupportedArchitectures=['arm64'], SupportedPlatform='macos')])
    (bundle / 'Info.plist').write_bytes(plistlib.dumps(info))
    shutil.copy2(SDK / 'Package.swift', package)
    shutil.copytree(SDK / 'Sources', package / 'Sources')


def ts_type(schema):
    if 'enum' in schema:
        return ' | '.join(json.dumps(value) for value in schema['enum'])
    if schema.get('type') == 'array':
        return f"Array<{ts_type(schema['items'])}>"
    if schema.get('type') == 'object' and 'properties' in schema:
        fields = '; '.join(f'{k}: {ts_type(v)}' for k, v in schema['properties'].items())
        return f'{{ {fields} }}'
    return {None: 'unknown', 'object': 'Record<string, string>', 'integer': 'number', 'number': 'number',
            'string': 'string', 'boolean': 'boolean'}[schema.get('type')]


def declarations(catalog):
    lines = ["// Generated from dormer list.",
             "export function call(name: 'list'): Array<{name: string, description: string, inputSchema: object}>;"]
    async_calls = ['export class Session {', '  constructor(executable?: string);', '  close(): Promise<void>;']
    lines.extend([
        'export type TabEvent = ({ v: 2; tabId: string } & (',
        '  | { type: "navigation.finished" | "popup.opened"; data: {tabId: string; url: string} }',
        '  | { type: "popup.failed" | "download.failed"; data: {code: string; error: string} }',
        '  | { type: "download.started"; data: {path: string; suggestedName: string} }',
        '  | { type: "download.finished"; data: {path: string} }',
        '  | { type: "handoff.shown" | "handoff.hidden" | "process.terminated"; data: object }))',
        '  | { v: 3; tabId: string; type: "backend.fallback"; data: {reason: string; detail: string; origin: string} };',
    ])
    for tool in catalog:
        schema = tool['inputSchema']
        fields = []
        for name, prop in schema['properties'].items():
            optional = '' if name in schema['required'] else '?'
            fields.append(f'  {name}{optional}: {ts_type(prop)};')
        required = '' if schema['required'] else '?'
        args = tool['name'] + '_args'
        if tool['name'] == 'media_transcode':
            lines.extend([f'export type {args} = {{', *fields, '} & (',
                          '  | { path: string; iosurfaceIds?: never; sceneTabId?: never; frameCount?: never; fps?: never }',
                          '  | { path?: never; iosurfaceIds: number[]; sceneTabId?: never; frameCount?: never }',
                          '  | { path?: never; iosurfaceIds?: never; sceneTabId: string; frameCount: number });'])
        else:
            lines.extend([f'export interface {args} {{', *fields, '}'])
        signature = f"call(name: '{tool['name']}', args{required}: {args})"
        result = '{events: TabEvent[]}' if tool['name'] == 'preview_events' else 'Record<string, unknown>'
        lines.append(f'export function {signature}: {result};')
        async_calls.append(f'  {signature}: Promise<{result}>;')
    lines.extend([*async_calls, '}'])
    return '\n'.join(lines) + '\n'


def assemble(package, work):
    if DARWIN:
        build_swift(package, work)
    copies = {
        'bin/dormer': BUILD / 'dormer', 'include/dormer.h': BUILD / 'dormer.h',
        'lib/dormer.node': BUILD / 'dormer.node',
        'examples/embed.rs': ROOT / 'examples/embed.rs', 'LICENSE': ROOT / 'LICENSE',
        'lib/index.mjs': BUILD / 'index.mjs', 'README.md': SDK / 'README.md',
        'python/dormer.py': SDK / 'python/dormer.py',
    }
    if DARWIN:
        copies['bin/dormer-worker'] = BUILD / 'dormer-worker'
    lib = 'libdormer.dylib' if DARWIN else 'libdormer.so'
    copies['lib/' + lib] = BUILD / lib
    for target, source in copies.items():
        path = package / target
        path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, path)
    ignore = ['.build', '.swiftpm', '__pycache__', '.DS_Store']
    if not DARWIN:
        ignore.append('Desktop')
    shutil.copytree(SDK / 'examples', package / 'examples', dirs_exist_ok=True,
                    ignore=shutil.ignore_patterns(*ignore))
    catalog = json.loads(subprocess.check_output([package / 'bin/dormer', 'list']))
    (package / 'lib/index.d.mts').write_text(declarations(catalog))
    (package / 'tools.json').write_text(json.dumps(catalog, indent=2) + '\n')


def main():
    DIST.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=DIST) as staging:
        stage = Path(staging)
        package = stage / NAME
        assemble(package, stage / 'source')
        variant = '-Metal' if METAL else ''
        archive = stage / f'{NAME}{variant}-{SLICE}.zip'
        shutil.make_archive(str(archive.with_suffix('')), 'zip', stage, NAME)
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        checksum = archive.with_suffix('.zip.sha256')
        checksum.write_text(f'{digest}  {archive.name}\n')
        env = dict(os.environ, DORMER_SCENE_RENDERER='vello') if METAL else os.environ
        subprocess.run([sys.executable, '-B', ROOT / 'tests/sdk.py', archive], env=env, check=True)
        # An optional Metal build must leave the installed default package intact.
        products = [archive, checksum] if METAL else [package, archive, checksum]
        backups = stage / 'previous'
        backups.mkdir()
        published = []
        try:
            for product in products:
                target = DIST / product.name
                if target.exists():
                    target.rename(backups / target.name)
                product.rename(target)
                published.append(target)
        except BaseException:
            for target in published:
                target.rename(stage / target.name)
            for previous in backups.iterdir():
                previous.rename(DIST / previous.name)
            raise
        print(f'Packaged {DIST / archive.name}')


if __name__ == '__main__':
    main()
