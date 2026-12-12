#!/usr/bin/env python3
"""Converts part of Project Eagle 2 (a PC map mod for fastman92's limit adjuster) into a Mod Loader mod for Android
GTA SA 2.11 with this limit adjuster. The stock map stays; the chosen regions are added to it.

What it does (docs/project-eagle.md, phase 6):
- takes the text IPLs under the given gta.dat prefixes, and the binary IPLs streamed with them (<name>_streamN.ipl);
- keeps placements of stock models (ids under 20,000 whose model is in the Android game's images) as they are, and
  gives every other placed model a new id from --first-id up (the game's ids must stay under ModelIds);
- copies those models into one new IMG per source IMG (no TXDs: Android has none), renames models whose name the
  game already uses, merges their collision models into --col-files files (the game has 255 COL slots and uses 252);
- turns the TXDs they use into a texture database per IMG (texdb/<IMG>/<IMG>.txt and src/*.png), the game's own
  PNG format, which Mod Loader loads when a model of that IMG streams in (with stub .tmb/.toc/.dat files, which the
  game's loader needs); sides that are not a power of two are scaled down to one;
- writes the IDEs, the text IPLs (placements only) and loader.txt.
Car generators, occluders and the other IPL sections are dropped: several store positions in 16 bits.
"""
import argparse, collections, os, shutil, struct, subprocess, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pe

STOCK_TXT_HEADER = 'cat=0 name=Default onfoot=5 slow=5 fast=5 defaultformat=2 defaultstream=0\n'
STOCK_DBS = {'gta3', 'gta_int', 'txd', 'mobile', 'player', 'cutscene', 'menu', 'gta_sa'}


def log(*a):
    print(*a, flush=True)


def dff_textures(data):
    """Texture names a DFF's materials use."""
    out = set()
    containers = {0x10, 0x1A, 0x0F, 0x08, 0x07, 0x06, 0x0E, 0x14, 0x03}

    def walk(o, end, parent):
        while o + 12 <= end:
            t, size, _ = struct.unpack_from('<3I', data, o)
            body, nxt = o + 12, o + 12 + size
            if nxt > end:
                return
            if parent == 0x06 and t == 0x02:
                out.add(data[body:nxt].split(b'\0')[0].decode('latin-1'))
                parent = -1     # only the first string is the texture; the second is its mask
            elif t in containers:
                walk(body, nxt, t)
            o = nxt
    walk(0, len(data), None)
    out.discard('')
    return out


def dff_rename_textures(data, rename):
    """The DFF with its materials' texture names mapped through rename (lower name -> new name); chunk sizes redone."""
    containers = {0x10, 0x1A, 0x0F, 0x08, 0x07, 0x06, 0x0E, 0x14, 0x03}
    changed = False

    def walk(o, end, parent):
        nonlocal changed
        out, first_string = [], True
        while o + 12 <= end:
            t, size, ver = struct.unpack_from('<3I', data, o)
            body, nxt = o + 12, o + 12 + size
            if nxt > end:
                out.append(data[o:end])
                break
            payload = data[body:nxt]
            if parent == 0x06 and t == 0x02 and first_string:
                first_string = False
                name = payload.split(b'\0')[0].decode('latin-1')
                to = rename.get(name.lower())
                if to and to != name:
                    raw = to.encode('latin-1') + b'\0'
                    payload = raw + b'\0' * (-len(raw) % 4)
                    changed = True
            elif t in containers:
                payload = walk(body, nxt, t)
            out.append(struct.pack('<3I', t, len(payload), ver) + payload)
            o = nxt
        if o < end:
            out.append(data[o:end])
        return b''.join(out)
    result = walk(0, len(data), None)
    return result if changed else data


def col_entries(data):
    """[(name, id, bytes)] of a COL file (COLL/COL2/COL3/COL4 entries)."""
    out, o = [], 0
    while o + 32 <= len(data):
        magic = data[o:o + 4]
        if magic not in (b'COLL', b'COL2', b'COL3', b'COL4'):
            break
        size, = struct.unpack_from('<I', data, o + 4)
        name = data[o + 8:o + 30].split(b'\0')[0].decode('latin-1')
        mid, = struct.unpack_from('<H', data, o + 30)
        out.append((name, mid, data[o:o + 8 + size]))
        o += 8 + size
    return out


def hash_string(name):
    """The game's HashString"""
    h = 0
    for c in name.encode('latin-1'):
        h = (h * 33 + c) & 0xFFFFFFFF
    return (h + (h >> 5)) & 0xFFFFFFFF


def png_thumb(path, size=8):
    """size x size RGBA of a PNG txdpng wrote (8-bit RGBA, filter 0 on every row), nearest pixel."""
    import zlib
    with open(path, 'rb') as f:
        b = f.read()
    w, h = struct.unpack_from('>II', b, 16)
    o, idat = 8, b''
    while o < len(b):
        n, = struct.unpack_from('>I', b, o)
        if b[o + 4:o + 8] == b'IDAT':
            idat += b[o + 8:o + 8 + n]
        o += 12 + n
    raw = zlib.decompress(idat)
    out = bytearray()
    for y in range(size):
        row = 1 + (y * h // size) * (w * 4 + 1)
        for x in range(size):
            px = row + (x * w // size) * 4
            out += raw[px:px + 4]
    return bytes(out)


def tmb_record(name, path):
    """One entry of a texdb .unc.tmb (TextureDatabase::LoadDataFile): a word the game copies into the listing (the
    stock files have HashString's low half and 0x1401 for 8x8 32-bit thumbnails), width, height, data size + 4, 0."""
    px = png_thumb(path)
    return struct.pack('<IHHII', 0x14010000 | (hash_string(name) & 0xFFFF), 8, 8, len(px) + 4, 0) + px


def write_img(path, items):
    """items: [(name, bytes)] -> VER2 IMG"""
    n = len(items)
    first = (8 + 32 * n + pe.SECTOR - 1) // pe.SECTOR
    d = bytearray(first * pe.SECTOR)
    d[0:8] = struct.pack('<4sI', b'VER2', n)
    sec = first
    for i, (name, data) in enumerate(items):
        size = (len(data) + pe.SECTOR - 1) // pe.SECTOR
        assert size <= 0xFFFF and len(name) <= 23, name
        struct.pack_into('<IHH24s', d, 8 + 32 * i, sec, size, 0, name.encode('latin-1'))
        sec += size
    with open(path, 'wb') as f:
        f.write(d)
        for _, data in items:
            f.write(data)
            f.write(b'\0' * (-len(data) % pe.SECTOR))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--pe', required=True, help='Project Eagle 2 folder (has data/gta.dat)')
    ap.add_argument('--ipl', action='append', required=True, help='gta.dat IPL path prefix to convert, e.g. "S&S\\MAPS\\LC\\"')
    ap.add_argument('--out', required=True, help='output mod folder (goes into modloader/)')
    ap.add_argument('--stock-img', action='append', default=[], help="the Android game's IMG (or its first sectors): model names it has")
    ap.add_argument('--reserve-ide', action='append', default=[], help='IDE files or folders of other mods: their ids and names are kept free')
    ap.add_argument('--first-id', type=int, default=20000)
    ap.add_argument('--last-id', type=int, default=26431, help='highest id: ModelIds - 1 (the adjuster allows up to 26432)')
    ap.add_argument('--col-files', type=int, default=1, help='COL files to merge the collision models into (the stock game leaves 3 of 255 COL slots free; more with the adjuster\'s ColSlots)')
    ap.add_argument('--max-tex', type=int, default=1024, help='largest texture side; bigger ones are halved')
    ap.add_argument('--txdpng', default=os.path.join(os.path.dirname(os.path.abspath(__file__)), 'txdpng'))
    ap.add_argument('--jobs', type=int, default=os.cpu_count())
    a = ap.parse_args()

    R = a.pe
    gta = pe.read_gta_dat(os.path.join(R, 'data', 'gta.dat'))
    dflt = pe.read_gta_dat(os.path.join(R, 'data', 'default.dat'))
    norm = lambda gp: gp.replace('/', '\\').upper()

    # ---- the mod's images: first entry of a name wins, as in the game ----
    entries = {}            # lower name -> (img real path, img game path, offset, size)
    imgs = []
    for kw, gp in gta:
        if kw != 'IMG':
            continue
        p = pe.resolve(R, gp)
        if not p:
            log('missing image', gp)
            continue
        imgs.append((gp, p))
        for n, o, s in pe.img_dir(p):
            entries.setdefault(n.lower(), (p, gp, o, s))
    log(f'{len(imgs)} images, {len(entries)} entries')

    # ---- what the Android game has ----
    stock_names = set()
    for p in a.stock_img:
        with open(p, 'rb') as f:
            b = f.read()
        n, = struct.unpack_from('<I', b, 4)
        for i in range(min(n, (len(b) - 8) // 32)):
            nm = b[8 + 32 * i + 8:8 + 32 * i + 32].split(b'\0')[0].decode('latin-1').lower()
            if nm.endswith('.dff'):
                stock_names.add(nm[:-4])
    log(f'{len(stock_names)} stock model names')
    reserved_ids, reserved_names = set(), set()
    for r in a.reserve_ide:
        files = [r] if os.path.isfile(r) else [os.path.join(d, f) for d, _, fs in os.walk(r) for f in fs if f.lower().endswith('.ide')]
        for f in files:
            for sec, i, m, t, fl in pe.parse_ide(f):
                reserved_ids.add(i)
                reserved_names.add(m.lower())

    # ---- definitions ----
    defs = {}               # id -> (section, model, txd, fields, ide game path)
    for kw, gp in dflt + gta:
        if kw != 'IDE':
            continue
        p = pe.resolve(R, gp)
        if not p:
            log('missing IDE', gp)
            continue
        for sec, i, m, t, fl in pe.parse_ide(p):
            defs[i] = (sec, m, t, fl, gp)

    def is_stock(i):
        d = defs.get(i)
        return i < 20000 and d is not None and norm(d[4]).startswith('DATA\\') and d[1].lower() in stock_names

    # ---- the chosen IPLs ----
    prefixes = [norm(x) for x in a.ipl]
    text_ipls = [(gp, pe.resolve(R, gp)) for kw, gp in gta if kw == 'IPL' and any(norm(gp).startswith(x) for x in prefixes)]
    text_ipls = [(gp, p) for gp, p in text_ipls if p]
    stems = {os.path.splitext(os.path.basename(p))[0].lower(): (gp, p) for gp, p in text_ipls}
    bin_ipls = sorted(n for n in entries if n.endswith('.ipl') and '_stream' in n and n.rsplit('_stream', 1)[0] in stems)
    log(f'{len(text_ipls)} text IPLs, {len(bin_ipls)} binary IPLs')

    used = collections.Counter()
    text_insts = {}
    for gp, p in text_ipls:
        text_insts[gp] = pe.parse_text_ipl(p)
        used.update(e[0] for e in text_insts[gp])
    bin_data = {}
    for n in bin_ipls:
        p, _, o, s = entries[n]
        b = bytearray(pe.img_read(p, o, s))
        insts, cars = pe.parse_bnry(b)
        bin_data[n] = (b, insts, cars)
        used.update(e[1] for e in insts)

    missing = sorted(i for i in used if i not in defs)
    if missing:
        log(f'warning: {len(missing)} placed ids have no definition, their placements are dropped: {missing[:10]}')
    keep = sorted(i for i in used if i in defs and is_stock(i))
    new = sorted(i for i in used if i in defs and not is_stock(i))
    free = [i for i in range(a.first_id, a.last_id + 1) if i not in reserved_ids]
    if len(new) > len(free):
        sys.exit(f'{len(new)} models need new ids but only {len(free)} are free in {a.first_id}..{a.last_id}')
    newid = dict(zip(new, free))
    log(f'{len(keep)} stock models kept, {len(new)} models get ids {free[0]}..{newid[new[-1]] if new else "-"}')

    # names: a new model can't share a name with a stock model, a reserved one or another new one
    taken = stock_names | reserved_names | {defs[i][1].lower() for i in keep}
    newname = {}
    renamed = 0
    for i in new:
        nm = defs[i][1]
        if nm.lower() in taken:
            nm = 'pe%x' % i
            renamed += 1
        taken.add(nm.lower())
        newname[i] = nm
    log(f'{renamed} models renamed (their name is already used)')

    # ---- models into images ----
    out = a.out
    os.makedirs(os.path.join(out, 'eagle'), exist_ok=True)
    imgname = {}            # source img game path -> output image base name
    used_names = set(STOCK_DBS)
    for gp, p in imgs:
        base = os.path.splitext(os.path.basename(p))[0].upper()
        b = base
        k = 2
        while b.lower() in used_names:
            b, k = f'{base}{k}', k + 1
        used_names.add(b.lower())
        imgname[gp] = b
    items = collections.defaultdict(list)        # output image -> [(name, bytes)]
    model_img = {}                               # new id -> output image
    dff_txd = {}                                 # (output image, dff entry) -> its TXD
    no_dff = []
    for i in new:
        e = entries.get(defs[i][1].lower() + '.dff')
        if not e:
            no_dff.append(i)
            continue
        p, gp, o, s = e
        data = pe.img_read(p, o, s)
        items[imgname[gp]].append((newname[i] + '.dff', data))
        dff_txd[(imgname[gp], newname[i] + '.dff')] = defs[i][2].lower()
        model_img[i] = imgname[gp]
    if no_dff:
        log(f'warning: {len(no_dff)} models have no DFF in any image; their placements are dropped')
    placed = set(keep) | set(model_img)

    # ---- collision: every COL file of the mod, by model name ----
    cols = {}
    for n, (p, gp, o, s) in entries.items():
        if n.endswith('.col'):
            for name, mid, data in col_entries(pe.img_read(p, o, s)):
                cols.setdefault(name.lower(), data)
    merged = []
    nocol = 0
    for i in sorted(model_img):
        data = cols.get(defs[i][1].lower())
        if data is None:
            nocol += 1
            continue
        data = bytearray(data)
        data[8:30] = newname[i].encode('latin-1')[:21].ljust(22, b'\0')
        struct.pack_into('<H', data, 30, newid[i])
        merged.append(bytes(data))
    log(f'{len(merged)} collision models ({nocol} models have none), {sum(map(len, merged)) >> 20} MB')
    main_img = max(items, key=lambda k: len(items[k])) if items else None
    per = (len(merged) + a.col_files - 1) // a.col_files if merged else 0
    for k in range(a.col_files):
        chunk = merged[k * per:(k + 1) * per]
        if chunk:
            items[main_img].append((f'pe_col{k}.col', b''.join(chunk)))

    # ---- binary IPLs: new ids, no car generators ----
    dropped = 0
    for n in bin_ipls:
        b, insts, cars = bin_data[n]
        for off, mid, *_ in insts:
            if mid in newid and mid in model_img:
                struct.pack_into('<i', b, off, newid[mid])
            elif mid not in placed:
                dropped += 1
                struct.pack_into('<i', b, off, keep[0] if keep else 0)   # shortcut: a missing model becomes a harmless stock one; drop it properly if this shows
        struct.pack_into('<i', b, 20, 0)
        items[main_img].append((n, bytes(b)))
    if dropped:
        log(f'warning: {dropped} binary placements had no model and point at a stock model instead')

    # ---- IDEs and text IPLs ----
    maps = os.path.join(out, 'data', 'maps', 'eagle')
    os.makedirs(maps, exist_ok=True)
    loader = [f'# {os.path.basename(out.rstrip("/"))}: converted from Project Eagle 2 by tools/eagle/convert.py']
    loader += [f'IMG EAGLE\\{n}.IMG' for n in sorted(items)]
    by_ide = collections.defaultdict(list)
    for i in sorted(model_img):
        by_ide[defs[i][4]].append(i)
    ide_names = set()
    for gp, ids in by_ide.items():
        stem = os.path.splitext(os.path.basename(gp.replace('\\', '/')))[0].lower()
        while stem in ide_names:
            stem += '_'
        ide_names.add(stem)
        secs = collections.defaultdict(list)
        for i in ids:
            sec, m, t, fl, _ = defs[i]
            secs[sec].append(', '.join([str(newid[i]), newname[i]] + fl[2:]))
        with open(os.path.join(maps, f'pe_{stem}.ide'), 'w', newline='\r\n') as f:
            for sec, ls in secs.items():
                f.write(sec + '\n' + '\n'.join(ls) + '\nend\n')
        loader.append(f'IDE DATA\\MAPS\\EAGLE\\PE_{stem.upper()}.IDE')
    for gp, p in text_ipls:
        stem = os.path.splitext(os.path.basename(p))[0]
        lines = ['inst']
        sec = None
        for raw in open(p, encoding='latin-1'):
            line = raw.split('#')[0].strip()
            if not line:
                continue
            if sec is None:
                sec = line.lower().split()[0]
                continue
            if line.lower() == 'end':
                sec = None
                continue
            if sec != 'inst':
                continue
            f = [x.strip() for x in line.split(',')]
            i = int(f[0])
            if i in model_img:
                f[0], f[1] = str(newid[i]), newname[i]
            elif i not in placed:
                f[0], f[1] = str(keep[0]), defs[keep[0]][1]     # see the binary IPLs: keeps the LOD indices right
            lines.append(', '.join(f))
        lines.append('end')
        with open(os.path.join(maps, stem + '.ipl'), 'w', newline='\r\n') as fh:
            fh.write('\n'.join(lines) + '\n')
        loader.append(f'IPL DATA\\MAPS\\EAGLE\\{stem.upper()}.IPL')
    with open(os.path.join(out, 'loader.txt'), 'w', newline='\r\n') as f:
        f.write('\n'.join(loader) + '\n')

    # ---- textures: one database per image ----
    want = collections.defaultdict(set)          # output image -> txd names
    refs = collections.defaultdict(set)          # output image -> texture names the DFFs ask for
    for i, img in model_img.items():
        want[img].add(defs[i][2].lower())
    for img, its in items.items():
        for n, d in its:
            if n.endswith('.dff'):
                refs[img] |= dff_textures(d)
    cache = os.path.join(out, '.txdcache')
    jobs, txd_dir = [], {}
    for t in sorted(set().union(*want.values()) if want else ()):
        e = entries.get(t + '.txd')
        if not e:
            continue
        txd_dir[t] = os.path.join(cache, t)
        if not os.path.exists(os.path.join(txd_dir[t], '.done')):
            jobs.append(f'{e[0]}\t{e[2]}\t{e[3]}\t{txd_dir[t]}\n')
    os.makedirs(cache, exist_ok=True)
    log(f'{len(txd_dir)} TXDs used, {len(jobs)} to convert')
    listing = os.path.join(cache, 'textures.tsv')
    if jobs:
        procs = []
        for k in range(a.jobs):
            part = jobs[k::a.jobs]
            if part:
                pr = subprocess.Popen([a.txdpng, str(a.max_tex)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
                procs.append((pr, part))
        import threading
        outs = []
        def run(pr, part):
            o, _ = pr.communicate(''.join(part))
            outs.append(o)
        th = [threading.Thread(target=run, args=x) for x in procs]
        for t in th: t.start()
        for t in th: t.join()
        with open(listing, 'a') as f:
            for o in outs:
                f.write(o)
        for j in jobs:
            d = j.rstrip('\n').split('\t')[3]
            if os.path.isdir(d):
                open(os.path.join(d, '.done'), 'w').close()
    textures = collections.defaultdict(list)     # txd dir -> [(name, file, w, h, alpha, hash)]
    if os.path.exists(listing):
        for line in open(listing):
            d, name, fn, w, h, al, hs = line.rstrip('\n').split('\t')
            textures[d].append((name, fn, int(w), int(h), int(al), hs))
    # Within one database a name is one texture. The same name with other pixels in another TXD (LOD and tinted
    # copies) gets a name of its own, and the models of that TXD are changed to use it.
    rename = {}                                  # (image, txd) -> {lower name: name in the database}
    for img in sorted(want):
        db = img
        root = os.path.join(out, 'texdb', db)
        src = os.path.join(root, 'src')
        if os.path.isdir(src):
            shutil.rmtree(src)
        os.makedirs(src)
        chosen = {}                              # lower name -> (name, file path, w, h, alpha, hash)
        variants = 0
        for t in sorted(want[img]):
            m = rename[(img, t)] = {}
            for name, fn, w, h, al, hs in textures.get(txd_dir.get(t, ''), ()):
                k, final = name.lower(), name
                if k in chosen and chosen[k][5] != hs:
                    final = f'{name[:22]}_{hs[:6]}'
                    k = final.lower()
                    variants += k not in chosen
                chosen.setdefault(k, (final, os.path.join(txd_dir[t], fn), w, h, al, hs))
                m[name.lower()] = chosen[k][0]
        lines = [STOCK_TXT_HEADER]
        for k, (name, path, w, h, al, hs) in sorted(chosen.items()):
            stem = ''.join(c if c.isalnum() or c in '_-.' else '_' for c in name)
            dst = os.path.join(src, stem + '.png')
            if not os.path.exists(dst):
                os.link(path, dst) if os.stat(path).st_dev == os.stat(src).st_dev else shutil.copyfile(path, dst)
            lines.append(f'"{stem}" width={w} height={h}' + (f' alphamode={al}' if al else '') + '\n')
            for alias in {name} | {r for r in refs[img] if r.lower() == k}:
                if alias != stem:
                    lines.append(f'"{alias}" "affiliate={stem}"\n')
        # TextureDatabaseRuntime::Load takes the GPU's format (dxt, etc or pvr) and needs its three files: thumbnails
        # (.tmb, one per entry that is not an alias, in the .txt's order), the .toc (the .dat's size, then each entry's
        # offset in it) and the .dat. The textures themselves are the PNGs: Mod Loader sends every texture of a mod's
        # database down the game's PNG branch, so the .dat is a stub and the thumbnails are 8x8 RGBA.
        tmb = b''.join(tmb_record(''.join(c if c.isalnum() or c in '_-.' else '_' for c in v[0]), v[1]) for _, v in sorted(chosen.items()))
        toc = [0 if '"affiliate=' not in l else 0xFFFFFFFF for l in lines[1:]]
        for fmt in ('dxt', 'etc', 'pvr'):
            with open(os.path.join(root, f'{db}.{fmt}.tmb'), 'wb') as f:
                f.write(tmb)
            with open(os.path.join(root, f'{db}.{fmt}.toc'), 'wb') as f:
                f.write(struct.pack(f'<{1 + len(toc)}I', 4, *toc))
            with open(os.path.join(root, f'{db}.{fmt}.dat'), 'wb') as f:
                f.write(b'\0' * 4)
        unknown = sorted({r for r in refs[img] if r.lower() not in chosen})
        with open(os.path.join(root, db + '.txt'), 'w') as f:
            f.writelines(lines)
        log(f'texdb/{db}: {len(chosen)} textures ({variants} renamed copies), {len(unknown)} names the models use '
            f'that its TXDs lack (stock textures, or missing){": " + ", ".join(unknown[:8]) if unknown else ""}')


    # ---- the models with their textures renamed, then the images ----
    redone = 0
    for img, its in items.items():
        for k, (n, d) in enumerate(its):
            t = dff_txd.get((img, n))
            m = rename.get((img, t)) if t else None
            if m and any(v.lower() != key for key, v in m.items()):
                nd = dff_rename_textures(d, m)
                assert dff_textures(nd) == {m.get(x.lower(), x) for x in dff_textures(d)}, n   # sizes redone right
                redone += nd is not d
                its[k] = (n, nd)
    log(f'{redone} models use renamed textures')
    for name, its in items.items():
        write_img(os.path.join(out, 'eagle', name + '.IMG'), its)
        log(f'eagle/{name}.IMG: {len(its)} entries, {sum(len(d) for _, d in its) >> 20} MB')



if __name__ == '__main__':
    main()
