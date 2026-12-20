"""Names the entries ue3_shader_scan --sfar wrote (<md5>.bin) with their archive paths (2026-12-10, ME3).

  python3 sfar_names.py <extract folder>

Each SFAR holds a file list (one path per line); an entry's md5 is that of its path, lower case. The list itself and
entries without a listed path keep their md5 names.
"""
import hashlib, os, sys

def main(root):
    named = unnamed = 0
    for dirpath, _, files in os.walk(root):
        bins = {f[:-4]: f for f in files if f.endswith('.bin') and len(f) == 36}
        paths = []
        for f in bins.values():
            p = os.path.join(dirpath, f)
            if os.path.getsize(p) > 4 << 20:
                continue
            data = open(p, 'rb').read()
            # The list's entry is md5 b55019cbf9d3da65d55b321c0019697c in every archive; paths start with /DLC/ or /BIOGame/.
            if f.startswith('b55019cbf9d3da65d55b321c0019697c') or (b'\n' in data and data[:1] == b'/' and b'/' in data[1:64]):
                paths = [l.strip() for l in data.decode('latin-1').splitlines() if l.strip()]
                break
        by_md5 = {}
        for l in paths:
            for form in (l, l.lower(), l.replace('\\', '/').lower()):
                by_md5[hashlib.md5(form.encode('latin-1')).hexdigest()] = l
        for h, f in bins.items():
            path = by_md5.get(h)
            if not path:
                unnamed += 1
                continue
            dest = os.path.join(dirpath, *[c for c in path.replace('\\', '/').split('/') if c])
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            os.replace(os.path.join(dirpath, f), dest)
            named += 1
    print(f'named {named}, unnamed {unnamed}')

if __name__ == '__main__':
    main(sys.argv[1])
