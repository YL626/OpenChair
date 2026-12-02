# Stdlib-only PDF text extraction (objects, object streams, ToUnicode CMaps, Tj/TJ).
import re, sys, zlib
data = open(sys.argv[1], 'rb').read()
objs = {}      # num -> dict/body bytes (without stream data)
streams = {}   # num -> decoded stream bytes

def inflate(hdr, raw):
    if b'FlateDecode' in hdr:
        try:
            return zlib.decompressobj().decompress(raw)
        except Exception:
            return b''
    return raw

for m in re.finditer(rb'(\d+)\s+0\s+obj\b', data):
    num = int(m.group(1))
    end = data.find(b'endobj', m.end())
    body = data[m.end():end]
    si = body.find(b'stream')
    if si >= 0 and re.match(rb'stream\r?\n', body[si:si + 8]):
        hdr = body[:si]
        s0 = si + (8 if body[si + 6:si + 8] == b'\r\n' else 7)
        raw = body[s0:body.rfind(b'endstream')]
        lm = re.search(rb'/Length\s+(\d+)(?!\s+0\s+R)', hdr)
        if lm:
            raw = raw[:int(lm.group(1))]
        objs[num] = hdr
        streams[num] = inflate(hdr, raw)
    else:
        objs[num] = body
# object streams
for num, hdr in list(objs.items()):
    if b'/ObjStm' in hdr and num in streams:
        s = streams[num]
        n = int(re.search(rb'/N\s+(\d+)', hdr).group(1))
        first = int(re.search(rb'/First\s+(\d+)', hdr).group(1))
        nums = list(map(int, s[:first].split()))
        pairs = [(nums[i], nums[i + 1]) for i in range(0, 2 * n, 2)]
        for k, (on, off) in enumerate(pairs):
            e = pairs[k + 1][1] if k + 1 < len(pairs) else len(s) - first
            objs.setdefault(on, s[first + off:first + e])

def ref(b, key):
    m = re.search(rb'/' + key + rb'\s+(\d+)\s+0\s+R', b)
    return int(m.group(1)) if m else None

def inline_dict(b, key):
    i = b.find(b'/' + key)
    if i < 0:
        return None
    j = b.find(b'<<', i)
    if j < 0 or b[i + len(key) + 1:j].strip():
        return None
    depth, k = 0, j
    while k < len(b):
        if b[k:k + 2] == b'<<':
            depth += 1; k += 2; continue
        if b[k:k + 2] == b'>>':
            depth -= 1; k += 2
            if depth == 0:
                return b[j:k]
            continue
        k += 1
    return None

def cmap(num):
    s = streams.get(num, b'')
    mp, width = {}, 1
    for blk in re.findall(rb'beginbfchar(.*?)endbfchar', s, re.S):
        for a, u in re.findall(rb'<([0-9A-Fa-f]+)>\s*<([0-9A-Fa-f]+)>', blk):
            width = max(width, len(a) // 2)
            mp[int(a, 16)] = bytes.fromhex(u.decode()).decode('utf-16-be', 'replace')
    for blk in re.findall(rb'beginbfrange(.*?)endbfrange', s, re.S):
        for a, b2, rest in re.findall(rb'<([0-9A-Fa-f]+)>\s*<([0-9A-Fa-f]+)>\s*(<[0-9A-Fa-f]+>|\[[^\]]*\])', blk):
            width = max(width, len(a) // 2)
            lo, hi = int(a, 16), int(b2, 16)
            if rest.startswith(b'['):
                us = re.findall(rb'<([0-9A-Fa-f]+)>', rest)
                for i, u in enumerate(us):
                    mp[lo + i] = bytes.fromhex(u.decode()).decode('utf-16-be', 'replace')
            else:
                base = int(rest[1:-1], 16)
                for c in range(lo, hi + 1):
                    v = base + (c - lo)
                    mp[c] = chr(v) if v < 0x110000 else '?'
    return mp, width

def fonts_for(page):
    res = ref(page, b'Resources')
    rb = objs.get(res, b'') if res else (inline_dict(page, b'Resources') or b'')
    fr = ref(rb, b'Font')
    fd = objs.get(fr, b'') if fr else (inline_dict(rb, b'Font') or b'')
    out = {}
    for name, n in re.findall(rb'/([A-Za-z0-9_+.-]+)\s+(\d+)\s+0\s+R', fd):
        f = objs.get(int(n), b'')
        tu = ref(f, b'ToUnicode')
        out[name] = cmap(tu) if tu else ({}, 1)
    return out

def unesc(s):
    out, i = bytearray(), 0
    while i < len(s):
        c = s[i]
        if c == 0x5c and i + 1 < len(s):
            n = s[i + 1]
            if n in b'01234567':
                j = i + 1; v = 0
                while j < len(s) and j < i + 4 and s[j] in b'01234567':
                    v = v * 8 + s[j] - 48; j += 1
                out.append(v & 255); i = j; continue
            out.append({0x6e: 10, 0x72: 13, 0x74: 9, 0x62: 8, 0x66: 12}.get(n, n)); i += 2; continue
        out.append(c); i += 1
    return bytes(out)

def decode(bs, f):
    mp, w = f
    if not mp:
        return bs.decode('latin-1')
    s = ''
    for i in range(0, len(bs) - w + 1, w):
        s += mp.get(int.from_bytes(bs[i:i + w], 'big'), '')
    return s

tok = re.compile(rb'\((?:\\.|[^\\)])*\)|<[0-9A-Fa-f\s]*>|\[|\]|/[^\s/\[\]()<>]+|[-+]?\d*\.?\d+|[A-Za-z\'"*]+')

def page_text(page):
    fonts = fonts_for(page)
    cont = page
    nums = []
    m = re.search(rb'/Contents\s*\[(.*?)\]', cont, re.S)
    if m:
        nums = [int(x) for x in re.findall(rb'(\d+)\s+0\s+R', m.group(1))]
    else:
        r = ref(cont, b'Contents')
        nums = [r] if r else []
    out, cur, stack, arr = [], ({}, 1), [], None
    for n in nums:
        s = streams.get(n, b'')
        for t in tok.findall(s):
            if t == b'[':
                arr = []; continue
            if t == b']':
                stack.append(arr); arr = None; continue
            if arr is not None:
                arr.append(t); continue
            if t in (b'Tj', b"'", b'"'):
                if stack:
                    out.append(dec(stack[-1], cur))
            elif t == b'TJ':
                if stack and isinstance(stack[-1], list):
                    for e in stack[-1]:
                        if e[:1] in (b'(', b'<'):
                            out.append(dec(e, cur))
                        else:
                            try:
                                if float(e) < -200: out.append(' ')
                            except ValueError: pass
            elif t == b'Tf':
                if len(stack) >= 2 and isinstance(stack[-2], bytes) and stack[-2].startswith(b'/'):
                    cur = fonts.get(stack[-2][1:], ({}, 1))
            elif t in (b'Td', b'TD', b'T*', b'ET', b'Tm'):
                out.append('\n')
            if t[:1].isalpha() or t in (b"'", b'"', b'*'):
                stack = []
            else:
                stack.append(t)
    return re.sub(r'\n\s*\n+', '\n', ''.join(out))

def dec(t, f):
    if t[:1] == b'(':
        return decode(unesc(t[1:-1]), f)
    h = re.sub(rb'\s', b'', t[1:-1])
    if len(h) % 2: h += b'0'
    return decode(bytes.fromhex(h.decode()), f)

# page order via /Pages tree
root = [n for n, b in objs.items() if re.search(rb'/Type\s*/Pages\b', b) and b'/Parent' not in b]
order = []
def walk(n):
    b = objs.get(n, b'')
    if re.search(rb'/Type\s*/Page\b', b):
        order.append(n); return
    m = re.search(rb'/Kids\s*\[(.*?)\]', b, re.S)
    for k in re.findall(rb'(\d+)\s+0\s+R', m.group(1) if m else b''):
        walk(int(k))
for r in root: walk(r)
for i, n in enumerate(order, 1):
    print(f'===== PAGE {i} =====')
    print(page_text(objs[n]))
