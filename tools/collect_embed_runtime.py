#!/usr/bin/env python3
import argparse, shutil
from pathlib import Path

def copy(src, dst):
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, dst)

def main():
    ap = argparse.ArgumentParser(description='Collect host-platform embed/app bytecode runtimes + native embed payload')
    ap.add_argument('--embed-build', required=True)
    ap.add_argument('--app-build', required=True)
    ap.add_argument('-o', '--out', required=True)
    args = ap.parse_args()
    out = Path(args.out)
    for build in [Path(args.embed_build), Path(args.app_build)]:
        rt = build / 'embed-runtime'
        if rt.exists():
            for p in rt.rglob('*'):
                if p.is_file():
                    copy(p, out / 'lib' / 'ski' / 'private' / 'embed' / p.relative_to(rt))
    names = [
        'libski_embed_bytecode_runtime-embed.dll','libski_embed_bytecode_runtime-app.dll',
        'libski_embed_bytecode_runtime-embed.so','libski_embed_bytecode_runtime-app.so',
        'libski_embed_bytecode_runtime-embed.dylib','libski_embed_bytecode_runtime-app.dylib',
    ]
    for build in [Path(args.embed_build), Path(args.app_build)]:
        for name in names:
            for p in [build / name, build / 'lib' / name, build / 'bin' / name]:
                if p.exists():
                    copy(p, out / 'lib' / 'ski' / 'runtime' / name)
    print(out)

if __name__ == '__main__':
    main()
