"""Run clients against the extracted release without relying on the source checkout."""
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import zipfile

DARWIN = sys.platform == 'darwin'
RPATH = '@loader_path/lib' if DARWIN else '$ORIGIN/lib'
# Linux links no Scene kernel, so its catalog omits these documented tools.
SCENE = {'scene_query', 'scene_diff', 'scene_audit', 'tab_fork', 'clock_step', 'scene_render'}

from integration import site


def run(directory, *args, **kwargs):
    return subprocess.check_output(args, cwd=directory, timeout=180, text=True, **kwargs)


def png_size(data):
    assert data.startswith(b'\x89PNG\r\n\x1a\n')
    return struct.unpack('>II', data[16:24])


def check_scene(package):
    # Exercise the shipped module map and its link directives, including Rust.
    root = package/'CDormer.xcframework/macos-arm64'
    source = Path(__file__).resolve().with_name('abi.c')
    run(package, 'clang', '-Wall', '-Wextra', '-Werror', '-fmodules', '-fmodules-cache-path=modules',
        source, '-I', root/'Headers', root/'libCDormer.a', '-o', 'scene-abi')
    assert 'Scene C ABI passed' in run(package, './scene-abi')


def check_python(package, url, output, catalog):
    sys.path.insert(0, str(package / 'python'))
    from dormer import DormerError, Session
    with Session() as kit:
        assert kit.tools() == catalog
        with kit.prepare(width=640, height=360) as tab:
            assert tab.navigate(url)['url'] == url
            assert tab.evaluate('document.title') == 'SDK'
            width, height = png_size(tab.capture_png())
            assert width >= 640 and width * 360 == height * 640
            try:
                tab.call('preview_resize', width=0, height=42)
            except DormerError as error:
                assert error.tool == 'preview_resize'
            else:
                raise AssertionError('Invalid viewport accepted')
            assert tab.call('preview_status')['viewport']['width'] == 640
        try:
            tab.evaluate('1')
        except DormerError:
            pass
        else:
            raise AssertionError('Closed tab still usable')
    run(package, sys.executable, 'examples/capture.py', url, output,
        env=dict(os.environ, PYTHONPATH=str(package / 'python')))
    width, height = png_size(output.read_bytes())
    assert width >= 800 and width * 450 == height * 800


def check_mcp(package, catalog, output):
    calls = [('initialize', {'protocolVersion': '2025-06-18'}), ('tools/list', {}),
             ('tools/call', {'name': 'media_probe', 'arguments': {'path': str(output)}})]
    lines = [json.dumps(dict(jsonrpc='2.0', id=i, method=method, params=params))
             for i, (method, params) in enumerate(calls, 1)]
    lines.insert(1, '{"jsonrpc":"2.0","method":"notifications/initialized"}')
    replies = run(package, 'bin/dormer', 'mcp', input='\n'.join(lines) + '\n')
    init, tools, probe = [json.loads(line)['result'] for line in replies.splitlines()]
    assert init['serverInfo']['name'] == 'dormer'
    assert tools['tools'] == catalog
    assert not probe.get('isError')
    info = probe['structuredContent']
    assert info['type'] == 'image'
    assert (info['width'], info['height']) == png_size(output.read_bytes())


def main():
    with tempfile.TemporaryDirectory(prefix='dormer sdk ') as directory:
        tmp = Path(directory).resolve()
        archive = Path(sys.argv[1]).resolve()
        if DARWIN:
            run(tmp, 'ditto', '-x', '-k', archive, tmp)
        else:
            with zipfile.ZipFile(archive) as bundle:
                bundle.extractall(tmp)
        package = tmp / 'Dormer'
        if not DARWIN:
            (package / 'bin/dormer').chmod(0o755)
        # Panic locations and Mach-O debug maps must not identify the builder.
        for product in package.rglob('*'):
            if product.is_file():
                data = product.read_bytes()
                assert b'/Users/' not in data and b'/private/var/folders/' not in data, product.relative_to(package)
        public = tmp / 'web'
        public.mkdir()
        (public / 'index.html').write_text('<title>SDK</title><p>fixture</p>')
        catalog = json.loads((package / 'tools.json').read_text())
        assert catalog == json.loads(run(package, 'bin/dormer', 'list'))
        declarations = (package / 'lib/index.d.mts').read_text()
        names = {tool['name'] for tool in catalog}
        assert len(names) == len(catalog)
        for tool in catalog:
            schema = tool['inputSchema']
            assert schema['additionalProperties'] is False
            assert set(schema['required']) <= schema['properties'].keys()
            if tool['_meta']['capability'] == 'web':
                assert tool['name'].startswith('preview_')
        direct, session = declarations.split('export class Session {')
        for source, expected in [(direct, names | {'list'}), (session, names)]:
            calls = re.findall(r"call\(name: '([^']+)'", source)
            assert sorted(calls) == sorted(expected), calls
        guide = (package / 'README.md').read_text()
        example = re.search(r'bin/dormer session <<.JSONL.\n(.*?)\nJSONL', guide, re.S)[1]
        opened, value, closed = map(json.loads, run(package, 'bin/dormer', 'session', input=example+'\n').splitlines())
        assert opened['backend']=='wk' and value=={'value':42} and closed['closed']==opened['tabId']
        results = guide.split('## Tool results\n', 1)[1]
        documented = [name for line in results.splitlines() if line.startswith('| `')
                      for name in re.findall(r'`([^`]+)`', line.split('|')[1])]
        assert len(catalog) == (30 if DARWIN else 24)
        assert sorted(documented) == sorted(names | (set() if DARWIN else SCENE)), documented
        run(package, 'clang', '-Wall', '-Wextra', '-Werror', 'examples/catalog.c',
            '-Iinclude', '-Llib', '-ldormer', f'-Wl,-rpath,{RPATH}', '-o', 'catalog')
        assert json.loads(run(package, './catalog')) == catalog
        if DARWIN:
            check_scene(package)
            run(package, sys.executable, '-B', Path(__file__).with_name('worker.py').resolve(),
                env=dict(os.environ, DORMER_TEST_SDK=str(package)))
        output = tmp / 'web capture.png'
        with site(public) as url:
            check_python(package, url, output, catalog)
            rustc = os.environ.get('RUSTC', str(Path.home() / '.cargo/bin/rustc'))
            run(package, rustc, '--edition', '2021', 'examples/embed.rs', '-L', 'lib',
                '-C', f'link-arg=-Wl,-rpath,{RPATH}', '-o', 'embed')
            assert 'closed' in run(package, './embed', url)
        check_mcp(package, catalog, output)
        node = """
          import {call} from './lib/index.mjs';
          const info = call('media_probe', {path: process.argv[1]});
          if (info.type !== 'image') throw Error('probe');
          console.log(JSON.stringify(call('list')));
        """
        assert json.loads(run(package, 'node', '--input-type=module', '-e', node, output)) == catalog
        assert run(package, 'node', 'examples/preview.mts').strip() == '42'
        assert run(package, 'node', 'examples/session.mts').strip() == 'one, two'
        assert all(item['_meta']['version'] == (3 if item['_meta']['capability'] == 'scene' else 2) for item in catalog)
        print('Extracted CLI, C, Python, Rust, Node, TypeScript and MCP passed', flush=True)
        if DARWIN:
            # Cold Swift module compilation can exceed the client's runtime deadline.
            options = ['--package-path', 'examples/Desktop', '-c', 'release']
            subprocess.run(['swift', 'build', '--jobs', os.environ.get('JOBS', '2'), *options],
                           cwd=package, timeout=600, check=True)
            desktop = run(package, 'swift', 'run', '--skip-build', *options, 'Desktop', '--check')
            assert 'Desktop embedding passed' in desktop
            print(desktop.strip())


if __name__ == '__main__':
    main()
