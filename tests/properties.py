"""Differential properties. Use WebKit as the oracle for supported DOM operations."""
from itertools import product
import json
import sys


def dom_edits(call):
    # All words of length 0..3 over three existing siblings, including repeated identities.
    words = [''.join(w) for n in range(4) for w in product('abc', repeat=n)]
    for backend in ('wk', 'scene'):
        call('preview_open', tabId=backend, backend=backend, url='about:blank')
    try:
        for op in ('replaceChildren', 'replaceWith', 'before', 'after', 'prepend', 'append', 'replaceChild'):
            samples = [w for w in words if len(w)==2] if op=='replaceChild' else words
            script = """(() => WORDS.map(word => {
                const p = document.createElement('div');
                const nodes = [...'abc'].map(id => { const n=document.createElement('i'); n.id=id; return n });
                p.append(...nodes);
                const parts = [...word].map(id => nodes['abc'.indexOf(id)]);
                const op = OP;
                const watch = new MutationObserver(()=>{});
                if (op==='replaceChildren' && word.length===1) watch.observe(p,{childList:true});
                let returned = true;
                if (op==='replaceChild') returned = p.replaceChild(...parts) === parts[1];
                else if (['before','after','replaceWith'].includes(op)) nodes[1][op](...parts);
                else p[op](...parts);
                const order = Array.from(p.children,n=>n.id).join('');
                const records = watch.takeRecords().map(r=>[r.removedNodes.length,r.addedNodes.length]);
                return [order, returned && nodes.every(n=>n.parentNode===(order.includes(n.id)?p:null)),records];
            }))()""".replace('WORDS', json.dumps(samples)).replace('OP', json.dumps(op))
            wk, scene = [call('preview_evaluate', tabId=b, expression=script)['value'] for b in ('wk','scene')]
            assert len(wk) == len(scene) == len(samples)
            for word, expected, actual in zip(samples, wk, scene):
                assert actual == expected and actual[1], (op, word, expected, actual)
    finally:
        for backend in ('wk','scene'):
            call('preview_close', tabId=backend)


def response_order(run):
    # Interleave three tab lanes and rejected commands across the 32-request boundary.
    for count in (31, 32, 33, 65):
        requests = []
        expected = {}
        counts = [0, 0, 0]

        def add(name, tab, field, value, **args):
            n = len(requests)
            key = n if n % 2 else f'key-"{n}'
            expected[key] = (field, value)
            requests.append(dict(name=name, arguments=dict(tabId=str(tab), **args)))

        engine = dict(backend='scene', clock='manual') if sys.platform=='darwin' else {}
        for tab in range(3):
            add('preview_open', tab, 'tabId', str(tab), url='about:blank', **engine)
        for i in range(count - 6):
            tab = i % 3
            if i % 5 == 0:
                add('unknown', tab, 'code', 'invalid_arguments')
            else:
                counts[tab] += 1
                add('preview_evaluate', tab, 'value', counts[tab], expression='globalThis.n=(globalThis.n||0)+1')
        for tab in range(3):
            add('preview_close', tab, 'closed', str(tab))
        for mode in ('session', 'mcp'):
            commands = [dict(id=key, v=2, **req) if mode=='session' else
                        dict(id=key, jsonrpc='2.0', method='tools/call', params=req)
                        for key,req in zip(expected,requests)]
            replies = run(commands,mode)
            assert len(replies)==count and {r['id'] for r in replies}==expected.keys()
            for reply in replies:
                field, value = expected[reply['id']]
                result = reply['result']
                if mode=='mcp':
                    assert reply['jsonrpc']=='2.0' and result.get('isError',False)==(field=='code')
                    result = result['structuredContent']
                else:
                    assert reply['v']==2
                assert result[field]==value, reply


def byte_ranges(evaluate, directory):
    # Every pair of endpoints in [0, size+1], plus all open and suffix variants.
    data = list(range(5))
    (directory/'range.bin').write_bytes(bytes(data))
    expected = {}
    for i in range(len(data)+2):
        expected[f'{i}-'] = data[i:]
        expected[f'-{i}'] = data[-i:] if i else []
        for j in range(len(data)+2):
            expected[f'{i}-{j}'] = data[i:j+1]
    script = """(async () => {
        const rows=[];
        for (const range of RANGES) {
            const r=await fetch('/range.bin',{headers:{Range:'bytes='+range}});
            rows.push([r.status,Array.from(new Uint8Array(await r.arrayBuffer()))]);
        }
        return rows;
    })()""".replace('RANGES',json.dumps(list(expected)))
    actual = evaluate(script)
    assert len(actual)==len(expected)
    for (header, body), result in zip(expected.items(), actual):
        assert result==[206 if body else 416, body], (header, result, body)
