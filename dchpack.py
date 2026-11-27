#!/usr/bin/env python3
"""dchpack - Firmware-Werkzeug fuer den D-Link DCH-S150 (HONEYBEE-Format).

Image-Aufbau:
  Header 0x48 Bytes
    0x00 u32 LE  Header-Laenge (0x48)
    0x04 u32 BE  Pruefsumme = Byte-Summe des Payloads (mod 2^32)
    0x08 u32 BE  Payload-Laenge
    0x0C u32 BE  Offset des Root-FS im Payload (Kernel-Bereich, 0xE0000)
    0x10 32s     Signatur "HONEYBEE-FIRMWARE-DCH-S150"
    0x30 16s     Version, z.B. "1.23.01"
    0x40  8s     Region "Default"
  Payload: uImage (Kernel) | Padding | SquashFS 4.0 (lzma, 128 KiB Bloecke), auf 4 KiB aufgefuellt
  Mod-Images tragen direkt hinter dem SquashFS (im Fuellbereich, vom Kernel ignoriert) die Markierung
  "DCHMOD:<version>\0". Der Header behaelt die Version der D-Link-Basisfirmware.

Befehle:
  dchpack.py info   <image>
  dchpack.py unpack <image> <verzeichnis>
  dchpack.py pack   <original-image> <rootfs-verzeichnis> <neues-image> [--mod-version X]
  dchpack.py diff   <image-a> <image-b>      (Dateiliste vergleichen)

Laeuft ohne root-Rechte: Geraetedateien (/dev/*) werden beim Packen aus dem
Original-Image uebernommen (mksquashfs-Pseudodateien) statt aus dem Verzeichnis.
"""
import argparse, os, re, struct, subprocess, sys, tempfile

HDR_LEN = 0x48
SIG = b'HONEYBEE-FIRMWARE-DCH-S150'
FW_PART_MAX = 0x4D0000      # Partition "firmware" (uImage + rootfs) laut /proc/mtd
ROOTFS_PART_MAX = 0x3F0000  # Partition "rootfs"


def die(msg):
    sys.exit(f'Fehler: {msg}')


def parse(path):
    d = open(path, 'rb').read()
    if len(d) < HDR_LEN or d[0x10:0x10 + len(SIG)] != SIG:
        die(f'{path} ist kein DCH-S150-Firmware-Image')
    hl = struct.unpack('<I', d[:4])[0]
    ck, plen, rofs = struct.unpack('>III', d[4:16])
    p = d[HDR_LEN:]
    if hl != HDR_LEN or len(p) != plen:
        die(f'{path}: Header-Laengen stimmen nicht')
    if sum(p) & 0xffffffff != ck:
        die(f'{path}: Pruefsumme stimmt nicht')
    return d[:HDR_LEN], p[:rofs], p[rofs:]


def build(hdr_tmpl, kernel, rootfs):
    payload = kernel + rootfs + b'\0' * ((-len(rootfs)) % 4096)
    hdr = bytearray(hdr_tmpl)
    struct.pack_into('>III', hdr, 4, sum(payload) & 0xffffffff, len(payload), len(kernel))
    return bytes(hdr) + payload


MOD_MARK = b'DCHMOD:'


def mod_version(rootfs):
    """Mod-Version aus der Markierung hinter dem SquashFS, sonst None."""
    if len(rootfs) < 48:
        return None
    used = struct.unpack_from('<Q', rootfs, 40)[0]
    if rootfs[used:used + len(MOD_MARK)] != MOD_MARK:
        return None
    return rootfs[used + len(MOD_MARK):].split(b'\0', 1)[0].decode(errors='replace')


def sqfs_listing(sqfs_path):
    out = subprocess.run(['unsquashfs', '-lls', '-d', '', sqfs_path],
                         capture_output=True, text=True, check=True).stdout
    return [l for l in out.splitlines() if re.match(r'^[-dlcbps][rwxsStT-]{9} ', l)]


def mode_bits(perm):
    m = 0
    for i, ch in enumerate(perm[1:10]):
        if ch not in '-ST':
            m |= 1 << (8 - i)
    if perm[3] in 'sS': m |= 0o4000
    if perm[6] in 'sS': m |= 0o2000
    if perm[9] in 'tT': m |= 0o1000
    return m


def device_nodes(sqfs_path):
    """(pfad, typ, modus, major, minor) aller Geraetedateien im SquashFS."""
    devs = []
    for l in sqfs_listing(sqfs_path):
        m = re.match(r'^([cb][rwxsStT-]{9})\s+\S+\s+(\d+),\s*(\d+)\s+\S+\s+\S+\s+(\S+)$', l)
        if m:
            devs.append((m.group(4).lstrip('/'), m.group(1)[0], mode_bits(m.group(1)),
                         int(m.group(2)), int(m.group(3))))
    return devs


def cmd_info(a):
    hdr, k, r = parse(a.image)
    ver = hdr[0x30:0x40].rstrip(b'\0').decode(errors='replace')
    mv = mod_version(r)
    print(f'Basisversion {ver}, ' + (f'Mod-Version {mv}, ' if mv else 'keine Mod-Markierung, ') +
          f'Kernel {len(k):#x} Bytes, Root-FS {len(r):#x} Bytes, Pruefsumme OK')


def cmd_unpack(a):
    _, kernel, rootfs = parse(a.image)
    os.makedirs(a.dir, exist_ok=True)
    open(os.path.join(a.dir, 'kernel.uimage'), 'wb').write(kernel)
    sq = os.path.join(a.dir, 'rootfs.sqfs')
    open(sq, 'wb').write(rootfs)
    # Als normaler Benutzer schlaegt das Anlegen der Geraetedateien fehl - das ist ok,
    # sie werden beim Packen aus dem Original uebernommen.
    r = subprocess.run(['unsquashfs', '-f', '-d', os.path.join(a.dir, 'root'), sq],
                       capture_output=True, text=True)
    if not os.path.isdir(os.path.join(a.dir, 'root', 'usr')):
        sys.stderr.write(r.stdout + r.stderr)
        die('unsquashfs fehlgeschlagen')
    print(f'Entpackt nach {a.dir}/root')


def cmd_pack(a):
    hdr, kernel, old_rootfs = parse(a.original)
    with tempfile.TemporaryDirectory() as t:
        osq = os.path.join(t, 'orig.sqfs')
        open(osq, 'wb').write(old_rootfs)
        devs = device_nodes(osq)
        pseudo = os.path.join(t, 'pseudo')
        with open(pseudo, 'w') as f:
            for path, typ, mode, ma, mi in devs:
                full = os.path.join(a.rootdir, path)
                if os.path.lexists(full):
                    os.remove(full)
                f.write(f'{path} {typ} {mode:o} 0 0 {ma} {mi}\n')
        sq = os.path.join(t, 'new.sqfs')
        subprocess.run(['mksquashfs', a.rootdir, sq, '-comp', 'lzma', '-b', '131072',
                        '-noappend', '-all-root', '-no-xattrs', '-quiet', '-no-progress',
                        '-pf', pseudo], check=True, stdout=subprocess.DEVNULL)
        rootfs = open(sq, 'rb').read()
        new_devs = device_nodes(sq)
    if a.mod_version:
        used = struct.unpack_from('<Q', rootfs, 40)[0]
        rootfs = rootfs[:used] + MOD_MARK + a.mod_version.encode()[:24] + b'\0'
        rootfs += b'\0' * ((-len(rootfs)) % 4096)
    if sorted(new_devs) != sorted(devs):
        die('Geraetedateien im neuen Image weichen vom Original ab')
    if len(rootfs) > ROOTFS_PART_MAX or len(kernel) + len(rootfs) > FW_PART_MAX:
        die(f'Root-FS zu gross ({len(rootfs)} Bytes, maximal {ROOTFS_PART_MAX})')
    img = build(hdr, kernel, rootfs)
    open(a.output, 'wb').write(img)
    parse(a.output)
    free = ROOTFS_PART_MAX - len(rootfs)
    print(f'{a.output}: {len(img)} Bytes, {len(devs)} Geraetedateien uebernommen, '
          f'{free // 1024} KiB Reserve in der Root-FS-Partition')


def cmd_diff(a):
    lists = []
    with tempfile.TemporaryDirectory() as t:
        for i, img in enumerate((a.a, a.b)):
            _, _, r = parse(img)
            p = os.path.join(t, f'{i}.sqfs')
            open(p, 'wb').write(r)
            # Rechte und Groesse vergleichen (Datum und Verzeichnisgroessen ignorieren)
            ent = {}
            for l in sqfs_listing(p):
                m = re.search(r'\d{4}-\d\d-\d\d \d\d:\d\d(?: (.*))?$', l)
                path = (m.group(1) or '/') if m else '?'
                path = path.split(' -> ')[0]
                f = l.split()
                ent[path] = (f[0], '' if f[0][0] == 'd' else f[2])
            lists.append(ent)
    A, B = lists
    for k in sorted(set(A) | set(B)):
        if k not in A: print(f'+ {k}')
        elif k not in B: print(f'- {k}')
        elif A[k] != B[k]: print(f'~ {k}  {A[k][0]} {A[k][1]} -> {B[k][0]} {B[k][1]}')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest='cmd', required=True)
    p = sp.add_parser('info'); p.add_argument('image'); p.set_defaults(f=cmd_info)
    p = sp.add_parser('unpack'); p.add_argument('image'); p.add_argument('dir'); p.set_defaults(f=cmd_unpack)
    p = sp.add_parser('pack'); p.add_argument('original'); p.add_argument('rootdir'); p.add_argument('output')
    p.add_argument('--mod-version'); p.set_defaults(f=cmd_pack)
    p = sp.add_parser('diff'); p.add_argument('a'); p.add_argument('b'); p.set_defaults(f=cmd_diff)
    a = ap.parse_args(); a.f(a)


if __name__ == '__main__':
    main()
