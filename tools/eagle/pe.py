"""Readers for a PC GTA SA (FLA) mod's files: gta.dat, IMG (VER2), IDE, text and binary IPL."""
import os, re, struct

SECTOR = 2048


def resolve(root, gamepath):
    """Game path (backslashes, any case) -> real path under root (case-insensitive lookup)."""
    cur = root
    for part in gamepath.replace('\\', '/').split('/'):
        if not part:
            continue
        hit = os.path.join(cur, part)
        if not os.path.exists(hit):
            low = part.lower()
            names = [n for n in os.listdir(cur) if n.lower() == low] if os.path.isdir(cur) else []
            if not names:
                return None
            hit = os.path.join(cur, names[0])
        cur = hit
    return cur


def read_gta_dat(path):
    """[(keyword, game path)] for IMG/IDE/IPL/COLFILE... lines, in order."""
    out = []
    for line in open(path, encoding='latin-1'):
        line = line.split('#')[0].strip()
        if not line:
            continue
        kw, _, rest = line.partition(' ')
        out.append((kw.upper(), rest.strip()))
    return out


def img_dir(path):
    """[(name, offset in sectors, size in sectors)] of a VER2 IMG."""
    with open(path, 'rb') as f:
        magic, n = struct.unpack('<4sI', f.read(8))
        if magic != b'VER2':
            raise ValueError(path + ': not VER2')
        d = f.read(32 * n)
    out = []
    for i in range(n):
        off, stream, arch, name = struct.unpack_from('<IHH24s', d, 32 * i)
        out.append((name.split(b'\0')[0].decode('latin-1'), off, arch or stream))
    return out


def img_read(path, off, size):
    with open(path, 'rb') as f:
        f.seek(off * SECTOR)
        return f.read(size * SECTOR)


# IDE sections whose lines start with "id, model, txd"
MODEL_SECTIONS = {'objs', 'tobj', 'anim', 'weap', 'hier', 'cars', 'peds'}


def parse_ide(path):
    """[(section, id, model, txd, fields)] for model lines."""
    out, sec = [], None
    for raw in open(path, encoding='latin-1'):
        line = raw.split('#')[0].strip()
        if not line:
            continue
        low = line.lower()
        if sec is None:
            sec = low.split()[0]
            continue
        if low == 'end':
            sec = None
            continue
        if sec in MODEL_SECTIONS:
            f = [x.strip() for x in line.split(',')]
            try:
                out.append((sec, int(f[0]), f[1], f[2], f))
            except (ValueError, IndexError):
                pass
    return out


def parse_text_ipl(path):
    """inst lines: [(id, model, interior, x, y, z, lod)]"""
    out, sec = [], None
    for raw in open(path, encoding='latin-1'):
        line = raw.split('#')[0].strip()
        if not line:
            continue
        low = line.lower()
        if sec is None:
            sec = low.split()[0]
            continue
        if low == 'end':
            sec = None
            continue
        if sec == 'inst':
            f = [x.strip() for x in line.split(',')]
            try:
                out.append((int(f[0]), f[1], int(f[2]), float(f[3]), float(f[4]), float(f[5]), int(f[10])))
            except (ValueError, IndexError):
                pass
    return out


BNRY_INST = 40   # float pos[3], rot[4], int32 id, interior, lod
BNRY_CAR = 48    # float pos[3], angle, int32 model, ...


def parse_bnry(data):
    """(insts [(offset of id field, id, x, y, z, lod)], cars [(offset of model field, model)])"""
    if data[:4] != b'bnry':
        raise ValueError('not a binary IPL')
    n_inst, = struct.unpack_from('<i', data, 4)
    n_cars, = struct.unpack_from('<i', data, 20)
    o_inst, = struct.unpack_from('<i', data, 28)
    o_cars, = struct.unpack_from('<i', data, 60)
    insts = []
    for i in range(n_inst):
        o = o_inst + BNRY_INST * i
        x, y, z = struct.unpack_from('<3f', data, o)
        mid, interior, lod = struct.unpack_from('<3i', data, o + 28)
        insts.append((o + 28, mid, x, y, z, lod))
    cars = []
    for i in range(n_cars):
        o = o_cars + BNRY_CAR * i
        cars.append((o + 16, struct.unpack_from('<i', data, o + 16)[0]))
    return insts, cars
