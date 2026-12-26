"""Exercise release entry points only. Every program, fixture and assertion is mandatory."""
import base64
import contextlib
import functools
import http.server
import json
import random
from pathlib import Path
import sys
from fractions import Fraction
import struct
import subprocess
import tempfile
import threading
import uuid

from browser_v2 import browser_v2, concurrent, ordering
from properties import byte_ranges, dom_edits
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'bench'))
from frames import exact


def run(*args):
    return subprocess.check_output(args, text=True, timeout=90)


def cli(tool, **arguments):
    return json.loads(run('build/dormer', tool, json.dumps(arguments)))


def center_gray(image):
    # Decode independently so a stale screenshot or incorrect seek cannot pass on dimensions alone.
    pixel = subprocess.check_output(['ffmpeg','-v','error','-i','pipe:0','-vf','format=gray,crop=1:1',
                                     '-f','rawvideo','pipe:1'],input=base64.b64decode(image['data']),timeout=10)
    assert len(pixel) == 1
    return pixel[0]


class Server:
    def __enter__(self):
        self.process = subprocess.Popen(['build/dormer', 'mcp'], text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.count = 0
        self.process.stdin.write('bad\n')
        self.process.stdin.flush()
        assert json.loads(self.process.stdout.readline())['error']['code'] == -32700
        assert self.rpc('initialize', {'protocolVersion':'2025-06-18'})['protocolVersion'] == '2025-06-18'
        self.process.stdin.write('{"jsonrpc":"2.0","method":"notifications/initialized"}\n')
        assert self.rpc('ping') == {}
        self.tools = {t['name'] for t in self.rpc('tools/list')['tools']}
        assert self.tools == {t['name'] for t in json.loads(run('build/dormer', 'list'))}
        self.used = set()
        return self

    def __exit__(self, *_):
        self.process.stdin.close()
        assert self.process.wait(timeout=10) == 0

    def rpc(self, method, params=None):
        self.count += 1
        request = dict(jsonrpc='2.0', id=str(self.count), method=method, params=params or {})
        print(json.dumps(request), file=self.process.stdin, flush=True)
        reply = json.loads(self.process.stdout.readline())
        assert reply['id'] == request['id'] and 'result' in reply, reply
        return reply['result']

    def call(self, name, fail=False, **arguments):
        result = self.rpc('tools/call', dict(name=name, arguments=arguments))
        assert result.get('isError',False) == fail, (name, str(result)[:350])
        if fail:
            return result['content'][0]['text']
        self.used.add(name)
        obj = result['structuredContent']
        if 'screenshot' in obj:
            image = obj['screenshot']
            # MCP sends the PNG once, in the image block.
            assert result['content'][1]['type'] == 'image' and image['data'] is None
            image['data'] = result['content'][1]['data']
            png = base64.b64decode(image['data'], validate=True)
            assert png.startswith(b'\x89PNG\r\n\x1a\n')
            assert struct.unpack('>II',png[16:24]) == (image['width'],image['height'])
        return obj


class Handler(http.server.SimpleHTTPRequestHandler):
    gate = threading.Barrier(5,timeout=8)

    def do_GET(self):
        if self.path=='/gate':
            self.gate.wait()
            self.path='/index.html'
        super().do_GET()

    def log_message(self, *_):
        pass


@contextlib.contextmanager
def site(directory):
    handler = functools.partial(Handler, directory=str(directory))
    with http.server.ThreadingHTTPServer(('127.0.0.1', 0),handler) as server:
        thread = threading.Thread(target=server.serve_forever,daemon=True)
        thread.start()
        try:
            yield f'http://127.0.0.1:{server.server_port}/'
        finally:
            server.shutdown()
            thread.join()


def browser(call, directory, url):
    root = str(directory)
    call('preview_open', url='file:///etc/', fail=True)
    call('preview_open', url='about:blank', lockOrigin=True, fail=True)
    call('preview_open', url='about:blank', root=root, fail=True)
    call('preview_open', url='about:config', fail=True)
    call('preview_open', url='about:blank', width=635, height=447)
    blank = call('preview_capture')['screenshot']
    assert call('preview_navigate', url=url)['url'] == url
    # Odd dimensions exercise row padding and unequal strip lengths at 1x and 2x.
    call('preview_evaluate', expression="document.documentElement.innerHTML='<body style=\"background:#ff0000\"></body>'")
    image = call('preview_capture')['screenshot']
    assert image['data'] != blank['data']
    pixels = subprocess.check_output(['ffmpeg','-v','error','-xerror','-err_detect','crccheck+explode',
                                      '-i','pipe:0','-pix_fmt','rgba','-f','rawvideo','pipe:1'],
                                     input=base64.b64decode(image['data']),timeout=10)
    assert pixels == b'\xff\x00\x00\xff' * (image['width'] * image['height'])
    call('preview_close')
    call('preview_open', url='kit://app/', root=root, width=400, height=300)
    assert call('preview_status')['url'] == 'kit://app/'
    call('preview_navigate', url=url, fail=True)
    snapshot = call('preview_snapshot', includeImage=True)
    assert 'Push' in snapshot['dom'] and snapshot['accessibilityTree'][0]['name'] == 'Name'
    ref = snapshot['interactiveElements'][0]['locator']
    call('preview_act', action='type', locator=ref, text='café', clear=True)
    call('preview_act', action='click', locator='button')
    call('preview_act', action='scroll', deltaY=120)
    def evaluate(expression):
        return call('preview_evaluate',expression=expression)['value']
    assert evaluate('document.querySelector("input").value') == 'café'
    assert evaluate('scrollY') == 120
    call('preview_snapshot')
    call('preview_act', action='click', locator=ref, fail=True)
    call('preview_send',message={'hello':42})
    assert call('preview_receive')['messages'] == [{'hello':42}]
    assert call('preview_receive')['messages'] == []
    for header, status, length in [('bytes=3-6',206,4),('bytes=-9',206,9),('bytes=1-',206,131071),
                                   ('bytes=999999-',416,0),('bytes=2-1',416,0),('bytes=0-3,5-6',416,0)]:
        result = evaluate("fetch('/data.bin',{headers:{Range:'"+header+"'}}).then(async r=>[r.status,(await r.arrayBuffer()).byteLength])")
        assert result == [status,length], (header,result)
    byte_ranges(evaluate, directory)
    assert evaluate("fetch('/outside.txt').then(r=>r.status)") == 404
    trace = call('preview_trace', clear=True)
    assert trace['networkEntries'] and any(e['text']=='pressed' for e in trace['consoleEntries'])
    assert call('preview_resize',width=512,height=256)['viewport']['width']==512
    for color, expected in [('black',0), ('white',255)]:
        evaluate(f'document.body.style.background="{color}"')
        shot = call('preview_capture')['screenshot']
        assert shot['width'] >= 512 and center_gray(shot) == expected
    call('preview_close')
    profile = str(uuid.uuid4())
    call('preview_open',url=url,profile=profile,lockOrigin=True)
    call('preview_navigate',url='about:blank',fail=True)
    call('preview_navigate',url=url+'index.html')
    evaluate("document.cookie='kit=yes; max-age=300; path=/'")
    assert any(c['name']=='kit' for c in call('preview_cookies')['cookies'])
    call('preview_navigate',url=url.replace('127.0.0.1','localhost'),fail=True)
    call('preview_send',message=True,fail=True)
    call('preview_close')
    call('preview_open',url=url,profile=profile)
    assert evaluate('document.cookie') == 'kit=yes'
    evaluate("document.cookie='kit=; max-age=0; path=/'")
    call('preview_close')
    call('preview_open',url=url,open=True)
    assert call('preview_status')['visible'] and not call('preview_cookies')['cookies']
    call('preview_close')
    print('WebKit automation, window, profile, IPC and range tests passed')


def media(call, tmp, clip):
    path = str(clip)
    info = call('media_probe',path=path)
    assert (info['width'],info['height'],info['fps'],info['audioTracks']) == (640,360,30,1),info
    assert cli('media_probe',path=path) == info
    assert json.loads(run('node','examples/embed.mts','media_probe',json.dumps({'path':path}))) == info
    call('film_frames',path=path,seconds=[8],fail=True)
    call('film_frames',path=path,count=2,frames=[1],fail=True)
    image = call('film_frames',path=path,frames=[15])
    assert image['screenshot']['width']==640 and '0.500' in image['text']
    # Frame 15 alone has a white center marker. The clip uses reordered H.264 frames.
    assert center_gray(image['screenshot']) > 250
    assert center_gray(call('film_frames',path=path,seconds=[0.5],maxSize=320)['screenshot']) > 250
    assert center_gray(call('film_frames',path=path,frames=[14])['screenshot']) < 10
    sheet = call('film_frames',path=path,seconds=[1,0,1],columns=3,maxSize=160)
    assert sheet['screenshot']['width']==480 and sheet['text'].startswith('1.000 s, 0.000 s')
    # Every frame is brighter than the one before. A skipped reference or wrong keyframe changes a tile.
    order = random.Random(47).sample([0,3,14,15,16,29,30,31,44,45,46,58],8)
    for codec in ('libx264','libx265'):
        ramp = str(tmp/(codec+'.mp4'))
        subprocess.run(['ffmpeg','-v','error','-f','lavfi','-i','color=s=640x360:r=30:d=2,geq=lum=16+N*3:cb=128:cr=128',
            '-c:v',codec,'-g','15','-bf','3','-pix_fmt','yuv420p','-tag:v','hvc1' if codec=='libx265' else 'avc1',
            '-x265-params' if codec=='libx265' else '-x264-params','log-level=none' if codec=='libx265' else 'b-pyramid=normal',ramp],
            check=True,timeout=30)
        # A repeated time takes AVFoundation's general path. Both paths must agree.
        seen = []
        for frames in (order,[*order,order[0]]):
            data = base64.b64decode(call('film_frames',path=ramp,frames=frames,columns=9,maxSize=160)['screenshot']['data'])
            pixels = subprocess.check_output(['ffmpeg','-v','error','-i','pipe:0','-vf','format=gray','-f','rawvideo','-'],
                                             input=data,timeout=10)
            seen.append([pixels[45*len(frames)*160+i*160+80] for i in range(len(frames))])
        ranked = [t for _,t in sorted(zip(order,seen[0]))]
        assert seen[1] == [*seen[0], seen[0][0]] and all(a < b for a,b in zip(ranked,ranked[1:])), (codec,seen)
    # A frame number is that frame at every common rate. Eight grey levels repeat, one per frame.
    for rate in ('24000/1001','25','30000/1001','30','50','60000/1001'):
        steps = str(tmp/(rate.replace('/','_')+'.mp4'))
        subprocess.run(['ffmpeg','-v','error','-f','lavfi','-i',f"color=s=320x180:r={rate}:d=5,geq=lum='16+mod(N,8)*28':cb=128:cr=128",
            '-c:v','libx264','-g','30','-bf','2','-pix_fmt','yuv420p',steps],check=True,timeout=30)
        last = round(5*Fraction(rate))-1
        # Probe both neighbours of every GOP boundary, including fractional frame rates.
        wanted = sorted({0,1,2,3,7,23,59,100,101,last-1,last} |
                        {n+i for n in range(30,last,30) for i in (-1,0,1) if n+i<=last})
        shown = [round(center_gray(call('film_frames',path=steps,frames=[n])['screenshot'])/32.6) for n in wanted]
        assert shown == [n%8 for n in wanted], (rate,wanted,shown)
        call('film_frames',path=steps,frames=[last+1],fail=True)
        if rate=='30':
            for n in (1, 10, 27):
                still = tmp/f'step-{n}.png'
                call('film_frames',path=steps,frames=[n],output=str(still))
                exact(still, steps, [n/30])
    # 10-bit video keeps its depth. The fast 8-bit decoder must leave it to the image generator.
    deep = str(tmp/'deep.mp4')
    subprocess.run(['ffmpeg','-v','error','-f','lavfi','-i','testsrc2=s=320x180:r=30:d=1','-c:v','libx265','-x265-params','log-level=none',
        '-pix_fmt','yuv420p10le','-tag:v','hvc1',deep],check=True,timeout=30)
    for number in (0, 1, 20, 29):
        assert base64.b64decode(call('film_frames',path=deep,frames=[number])['screenshot']['data'])[24] == 16
    out = str(tmp/'sheet.png')
    call('film_frames',path=path,count=4,output=out)
    assert cli('media_probe',path=out)['type']=='image'
    call('film_frames',path=path,count=4,output=out,fail=True)
    call('image_thumbnails',paths=[out,path],directory=str(tmp),fail=True)
    assert not (tmp/'0000.jpg').exists()
    batch = call('image_thumbnails',paths=[out,out],directory=str(tmp),maxSize=100)
    assert len(batch['paths']) == 2 and all(cli('media_probe',path=p)['width']==100 for p in batch['paths'])
    for codec, options in [('h264',{}), ('hevc',{}), ('hevc',{'preferSpeed':False})]:
        output = str(tmp/(codec+('-quality' if options else '')+'.mp4'))
        assert call('media_transcode',path=path,output=output,codec=codec,**options)['hardware']
        meta = json.loads(run('ffprobe','-v','error','-show_streams','-of','json',output))['streams']
        assert {s['codec_name'] for s in meta} == {codec,'aac'}
        video = next(s for s in meta if s['codec_type']=='video')
        assert int(video['nb_frames'])==60 and video['width']==640
        run('ffmpeg','-v','error','-xerror','-i',output,'-f','null','-')
        call('media_transcode',path=path,output=output,codec=codec,fail=True)
    print('Media, codecs, CLI and Node-API passed')


def scene_concurrency():
    # A bounded long-running script must not block WebKit's independent main-thread lane.
    requests = [
        dict(name='preview_open', arguments=dict(url='about:blank', tabId='web', backend='wk')),
        dict(name='preview_open', arguments=dict(url='about:blank', tabId='local', backend='scene', clock='manual')),
        dict(v=2, id=1, name='preview_evaluate', arguments=dict(tabId='local', expression='while(true){}')),
        dict(v=2, id=2, name='preview_status', arguments=dict(tabId='web')),
        dict(v=2, id=3, name='preview_close', arguments=dict(tabId='local')),
        dict(v=2, id=4, name='preview_close', arguments=dict(tabId='web')),
    ]
    output = subprocess.check_output(['build/dormer','session'], text=True,
                                     input=''.join(json.dumps(r)+'\n' for r in requests), timeout=10)
    wk, scene, *replies = map(json.loads, output.splitlines())
    assert wk['backend']=='wk' and scene['backend']=='scene'
    ids = [reply['id'] for reply in replies]
    assert sorted(ids)==[1,2,3,4] and ids.index(2)<ids.index(1)<ids.index(3), replies
    assert next(r['result'] for r in replies if r['id']==1)['code']=='javascript'
    pending = [dict(name='preview_open',arguments=dict(backend='scene',url='about:blank',tabId=t)) for t in ('a','b')]
    pending.extend([dict(v=2,id=1,name='preview_wait_for',arguments=dict(condition='text',value='never',timeoutMs=300,tabId='a')),
                    dict(v=2,id=2,name='preview_status',arguments=dict(tabId='b'))])
    lines = subprocess.check_output(['build/dormer','session'], text=True,
                input=''.join(json.dumps(r)+'\n' for r in pending),timeout=10)
    replies = [json.loads(line) for line in lines.splitlines()[2:]]
    assert [r['id'] for r in replies] == [2,1] and replies[1]['result']['code']=='timeout', replies
    print('Scene waits yield to other tabs and JS timeouts leave WebKit responsive')


def scene_assets(call, root):
    app = root/'app'
    app.mkdir()
    call('preview_open',backend='scene',url='about:blank',clock='manual',width=8,height=8)
    call('preview_evaluate',expression="document.body.style.background='#fff'")
    call('scene_render',output=str(app/'mark.png'))
    call('preview_close')
    (app/'index.html').write_text("""<!doctype html><link rel="stylesheet" href="./page.css">
        <link rel="modulepreload" href="dep.js">
        <div id=caption>Pending</div><img id=mark src="/app/mark.png">
        <script type=module src="./entry.js"></script>""")
    (app/'page.css').write_text('body{margin:0} #caption{width:123px;height:20px}')
    (app/'entry.js').write_text('import { label } from "./dep.js"; document.querySelector("#caption").textContent=label')
    (app/'dep.js').write_text('export const label="Mounted"')
    args = dict(url='kit://app/app/index.html', root=str(root), backend='scene', clock='manual')
    assert call('preview_open', **args)['backend']=='scene'
    original = call('scene_query')
    nodes = {n['nodeKey']:n for n in original['nodes']}
    assert nodes['#caption']['name']=='Mounted' and nodes['#caption']['box']['w']==123, nodes
    assert nodes['#mark']['box']['w']==16, nodes
    for name in ('entry.js','dep.js','page.css','mark.png'):
        (app/name).unlink()
    call('tab_fork',newTabId='fork')
    assert call('scene_query',tabId='fork')['contentHash']==original['contentHash']
    call('preview_close',tabId='fork')
    call('preview_reload',fail=True)
    assert call('scene_query')==original
    call('preview_close')
    (app/'unsafe').symlink_to(root.parent/'outside.txt')
    for markup in ('<script src="./unsafe"></script>', '<link rel=stylesheet href="unsafe">',
                   '<img src="unsafe">','<script type=module>import "../../outside.txt"</script>'):
        (app/'index.html').write_text(markup)
        call('preview_open', **args, fail=True)
    call('preview_open',url='about:blank',backend='scene')
    call('preview_evaluate',expression="setTimeout(()=>document.body.innerHTML='<button id=ready>Ready</button>',30)")
    assert call('preview_wait_for',condition='selector',value='#ready',timeoutMs=1000)['value']
    call('preview_close')
    print('Scene local resources, immutable module replay, path policy and live waits passed')


def movie_concurrency(tmp):
    requests = [dict(name='preview_open',arguments=dict(backend='scene',clock='manual',
                url='about:blank',tabId=t,width=320,height=180)) for t in ('film','other')]
    requests.extend([
        dict(v=2,id=1,name='media_transcode',arguments=dict(sceneTabId='film',output=str(tmp/'parallel.mp4'),
                                                            codec='h264',frameCount=90)),
        dict(v=2,id=2,name='preview_status',arguments=dict(tabId='other')),
        dict(v=2,id=3,name='preview_close',arguments=dict(tabId='film')),
    ])
    lines = subprocess.check_output(['build/dormer','session'], text=True,
            input=''.join(json.dumps(r)+'\n' for r in requests),timeout=20)
    replies = [json.loads(line) for line in lines.splitlines()[2:]]
    assert [r['id'] for r in replies]==[2,1,3] and replies[1]['result'].get('frames')==90, replies


def continuous_video(call, tmp):
    call('preview_open',backend='scene',url='about:blank',clock='manual',width=160,height=90)
    call('preview_evaluate',expression="""document.body.style.background='white';
        setTimeout(()=>document.body.style.background='black', 1000)""")
    original = call('scene_query')
    for codec in ['h264','hevc']:
        path = str(tmp/(codec+'-direct.mp4'))
        result = call('media_transcode',sceneTabId='default',frameCount=120,fps=30,codec=codec,output=path)
        assert result['frames']==120 and result['hardware'], result
        clip = call('media_probe',path=path)
        assert (clip['width'],clip['height'],clip['fps'],clip['duration'])==(320,180,30,4), clip
        pixels = subprocess.check_output(['ffmpeg','-v','error','-threads','2','-i',path,'-vf','format=gray,crop=1:1',
                                          '-f','rawvideo','pipe:1'],timeout=15)
        assert len(pixels)==120 and min(pixels[:30])>245 and max(pixels[30:])<10, pixels
        assert call('scene_query')==original
    call('preview_evaluate',expression="setTimeout(()=>{ throw Error('frame failed') },20)")
    failed=tmp/'failed.mp4'
    call('media_transcode',sceneTabId='default',frameCount=12,codec='h264',output=str(failed),fail=True)
    assert not failed.exists()
    call('preview_close')
    print('Continuous H.264 and HEVC capture, all 120 frames, source isolation and abort cleanup passed')


def scene_backends(call, root, url):
    err = call('preview_open', url=url, backend='scene', fail=True)
    assert err and 'not linked' not in err, err
    assert 'backend=' in call('preview_open', url=url, clock='manual', fail=True)
    opened = call('preview_open', url=url, backend='auto', width=640, height=400)
    assert opened['backend'] == 'wk' and opened['clockMode'] == 'live'
    events = call('preview_events')['events']
    fallback = next((e for e in events if e['type'] == 'backend.fallback'), None)
    assert fallback and fallback['v'] == 3 and fallback['data']['reason'] == 'unsupported_feature' and fallback['data']['origin'] == url.rstrip('/'), events
    call('preview_evaluate', expression='document.body.innerHTML="<button id=tiny style=\\"position:absolute;left:10px;top:10px;width:12px;height:12px\\">Go</button><button id=other style=\\"position:absolute;left:12px;top:12px;width:80px;height:40px\\">Go</button>"')
    s1 = call('scene_query', interactiveOnly=True)
    assert s1['capability'] == 'wk_approx' and s1['rasterized'] is False and len(s1['nodes']) == 2, s1
    assert 'truncated' not in s1, s1
    call('preview_open', tabId='other-doc', url='about:blank')
    call('preview_evaluate', tabId='other-doc', expression="document.body.innerHTML='<button>Go</button>'")
    other = call('scene_query', tabId='other-doc', selector='button')
    across = call('scene_diff', fromSceneId=s1['sceneId'], toSceneId=other['sceneId'])
    assert len(across['removed']) == 2 and len(across['added']) == 1, across
    call('preview_close', tabId='other-doc')
    audit = call('scene_audit', checks=['overlap', 'hit_target', 'clip', 'contrast', 'occluded'], minHitPx=24)
    assert audit['capability'] == 'wk_approx'
    found = {i['check'] for i in audit['issues']}
    assert {'hit_target', 'overlap'} <= found, audit
    assert {'contrast', 'occluded'} <= set(audit['skippedChecks']), audit
    default_audit = call('scene_audit')
    assert set(default_audit['skippedChecks']) == {'contrast', 'orphan', 'occluded', 'cls'}, default_audit
    assert default_audit['truncated'] is False, default_audit
    call('preview_evaluate', expression='document.querySelector("#other").style.left="120px"')
    s2 = call('scene_query', selector='#other')
    assert len(s2['nodes']) == 1 and s2['nodes'][0]['box']['x'] == 120, s2
    diff = call('scene_diff', fromSceneId=s1['sceneId'], toSceneId=s2['sceneId'])
    assert diff['changed'] and diff['moved'] and diff['removed'], diff
    shot = call('scene_render', format='png')
    assert shot['capability'] == 'wk_approx' and shot['screenshot']['width'] >= 640
    assert 'backend=' in call('scene_render', format='iosurface', fail=True)
    call('scene_render', sceneId=s1['sceneId'], fail=True)
    call('scene_diff', fromSceneId=s1['sceneId'], toSceneId=s2['sceneId'], includePixels=True, fail=True)
    # The WebKit walk stops at 500 nodes. An audit that skipped the rest must say so.
    call('preview_evaluate', expression='document.body.innerHTML="<i>x</i>".repeat(600)')
    partial = call('scene_audit', checks=['hit_target'])
    assert partial['truncated'] is True and not partial['issues'], partial
    assert 'backend=' in call('tab_fork', newTabId='forked', fail=True)
    assert 'backend=' in call('clock_step', mode='manual', deltaMs=16, fail=True)
    call('preview_close')
    call('scene_diff', fromSceneId=s1['sceneId'], toSceneId=s2['sceneId'], fail=True)
    # Fallback after parsing happens on the Scene worker. No pending tab may
    # survive the transfer back to WebKit or a failed manual-clock request.
    (root/'needs-wk.html').write_text('<!doctype html><iframe></iframe>')
    fallback_args = dict(url='kit://app/needs-wk.html', root=str(root), backend='auto')
    call('preview_open', **fallback_args, clock='manual', fail=True)
    assert call('preview_open', **fallback_args)['backend'] == 'wk'
    events = [e for e in call('preview_events')['events'] if e['type']=='backend.fallback']
    assert len(events) == 1 and events[0]['data'] == dict(reason='missing_api', detail='iframe', origin='kit://app'), events
    call('preview_close')
    (root/'scene.html').write_text("""<!doctype html><button id="go" style="width:18px;height:18px">Go</button>
        <script>setTimeout(() => { document.getElementById('go').style.width = '120px' }, 50)</script>""")
    opened = call('preview_open', url='kit://app/scene.html', root=str(root), backend='auto',
                  clock='manual', width=320, height=180)
    assert opened['backend'] == 'scene' and opened['clockMs'] == 0, opened
    call('preview_open', url='about:blank', backend='wk', fail=True)
    before = call('scene_query', selector='#go')
    assert before['nodes'][0]['box']['w'] == 18 and not before['rasterized'], before
    saved = Path(call('preview_snapshot', save=True)['screenshotPath'])
    assert saved.read_bytes().startswith(b'\x89PNG'), saved
    saved.unlink()
    assert any(i['check']=='hit_target' for i in call('scene_audit')['issues'])
    call('preview_open', url='about:blank', tabId='taken', backend='wk')
    call('tab_fork', newTabId='taken', fail=True)
    call('preview_close', tabId='taken')
    fork = call('tab_fork', newTabId='copy')
    assert fork['forkedFrom'] == 'default', fork
    first = call('scene_render', tabId='copy', format='iosurface')
    step = call('clock_step', tabId='copy', mode='manual', deltaMs=50)
    assert step['timersFired'] == 1 and step['clockMs'] == 50, step
    after = call('scene_query', tabId='copy', selector='#go')
    assert after['nodes'][0]['box']['w'] == 120 and call('preview_status')['clockMs'] == 0, after
    diff = call('scene_diff', fromSceneId=before['sceneId'], toSceneId=after['sceneId'], includePixels=True)
    assert diff['resized'] and diff['pixelDiffRatio'] > 0, diff
    second = call('scene_render', tabId='copy', format='iosurface')
    ids = [first['iosurfaceId'], second['iosurfaceId']]
    output = str(root.parent/'scene.mp4')
    encoded = call('media_transcode', iosurfaceIds=ids, output=output, codec='h264', fps=30)
    assert encoded['hardware'] and encoded['frames'] == 2, encoded
    info = call('media_probe', path=output)
    assert (info['width'],info['height']) == (640,360) and abs(info['duration'] - 2/30) < 0.001, info
    call('media_transcode', iosurfaceIds=ids, output=output+'.mp4', codec='h264', fail=True)
    call('preview_close', tabId='copy')
    call('preview_close')
    print('WK fallback, Scene fork, clock, diff and hardware encode passed')


def main():
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory).resolve()
        root = tmp/'site'
        root.mkdir()
        (root/'index.html').write_text('''<!doctype html><title>Fixture</title><body style="height:3000px">
            <input aria-label="Name"><button onclick="console.log('pressed')">Push</button>
            <script>addEventListener('native-message', e=>webkit.messageHandlers.native.postMessage(e.detail))</script>''')
        (root/'data.bin').write_bytes(bytes(range(256))*512)
        (tmp/'outside.txt').write_text('private fixture')
        (root/'outside.txt').symlink_to(tmp/'outside.txt')
        clip = tmp/'clip.mp4'
        run('ffmpeg','-v','error','-f','lavfi','-i','testsrc2=size=640x360:rate=30',
            '-f','lavfi','-i','sine=frequency=440','-t','2',
            '-vf',r'drawbox=288:148:64:64:black:fill,drawbox=288:148:64:64:white:fill:enable=eq(n\,15)',
            '-c:v','libx264','-bf','3','-c:a','aac',str(clip))
        with site(root) as url, Server() as server:
            print(run('build/abi',json.dumps(dict(path=str(clip))),json.dumps(dict(url=url))).strip())
            assert 'closed' in run('build/embed',url)
            browser(server.call,root,url)
            browser_v2(server,root,url)
            dom_edits(server.call)
            concurrent(url,Handler.gate)
            ordering()
            scene_concurrency()
            media(server.call,tmp,clip)
            scene_backends(server.call, root, url)
            scene_assets(server.call, root)
            continuous_video(server.call,tmp)
            movie_concurrency(tmp)
            assert len(server.tools) == 30 and server.used == server.tools, server.tools-server.used
            print(f'All {len(server.tools)} MCP tools passed')


if __name__ == '__main__':
    main()
