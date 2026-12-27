#!/usr/bin/env python3
import os, subprocess, sys, tempfile, ctypes, shutil

SKI = os.path.abspath(sys.argv[1])
REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))

def run(args, cwd=None):
    proc = subprocess.run(args, cwd=cwd, text=True, capture_output=True)
    if proc.returncode != 0:
        raise AssertionError(f"cmd failed: {args}\n{proc.stdout}\n{proc.stderr}")
    return proc

def find_runtime(dirpath, prefix, suffixes):
    for n in sorted(os.listdir(dirpath)):
        if n.startswith(prefix) and any(n.endswith(s) for s in suffixes):
            return os.path.join(dirpath, n)
    return None

def load_and_check(dll_path, expect_ok=True):
    lib = ctypes.CDLL(dll_path)
    lib.ski_engine_new.restype = ctypes.c_void_p
    lib.ski_engine_new.argtypes = [ctypes.c_void_p]
    engine = lib.ski_engine_new(None)
    if expect_ok:
        assert engine, 'engine is null'
        lib.ski_engine_free.argtypes = [ctypes.c_void_p]
        lib.ski_engine_free.restype = None
        lib.ski_engine_free(engine)
    else:
        assert not engine, f'expected null engine, got {engine}'
    if os.name == 'nt':
        kernel32 = ctypes.WinDLL('kernel32', use_last_error=True)
        kernel32.FreeLibrary.argtypes = [ctypes.c_void_p]
        kernel32.FreeLibrary(lib._handle)
    else:
        try:
            libdl = ctypes.CDLL('libdl.so.2')
        except OSError:
            libdl = ctypes.CDLL('libc.so.6')
        libdl.dlclose.argtypes = [ctypes.c_void_p]
        libdl.dlclose(lib._handle)

def main():
    ski_dir = os.path.dirname(SKI)
    exe_suffix = '.exe' if os.name == 'nt' else ''
    exe_rt = os.path.join(ski_dir, 'ski_bytecode_runtime' + exe_suffix)
    dll_suffixes = ['.dll', '.so', '.dylib']
    app_dll = find_runtime(ski_dir, 'libski_embed_bytecode_runtime-app', dll_suffixes)
    embed_dll = find_runtime(ski_dir, 'libski_embed_bytecode_runtime-embed', dll_suffixes)
    # also look in sibling embed build
    embed_build = os.path.join(REPO, 'build-msys2-embed')
    if not embed_dll and os.path.isdir(embed_build):
        embed_dll = find_runtime(embed_build, 'libski_embed_bytecode_runtime-embed', dll_suffixes)

    with tempfile.TemporaryDirectory() as tmp:
        app = os.path.join(tmp, 'app.ski')
        open(app,'w').write('let x = 1;\n')
        skie = os.path.join(tmp, 'app.skie')
        run([SKI, 'embed', 'build', app, '-o', skie])

        # exe append (.skie)
        if os.path.exists(exe_rt):
            out = os.path.join(tmp, 'app.exe')
            run([SKI, 'embed', 'append', skie, '--runtime', exe_rt, '-o', out])
            proc = subprocess.run([out], text=True, capture_output=True)
            assert proc.returncode == 0, (proc.returncode, proc.stdout, proc.stderr)

            # corrupted payload should fail
            bad = os.path.join(tmp, 'bad.exe')
            shutil.copy2(out, bad)
            with open(bad, 'r+b') as f:
                f.seek(-40, os.SEEK_END)
                b = bytearray(f.read(1))
                b[0] ^= 0xFF
                f.seek(-40, os.SEEK_END)
                f.write(b)
            proc = subprocess.run([bad], text=True, capture_output=True)
            assert proc.returncode != 0, 'corrupted payload should fail'

            # bad trailer magic should be treated as no attached image
            bad2 = os.path.join(tmp, 'bad2.exe')
            shutil.copy2(out, bad2)
            with open(bad2, 'r+b') as f:
                f.seek(-2, os.SEEK_END)
                f.write(b'XX')
            proc = subprocess.run([bad2], text=True, capture_output=True)
            assert proc.returncode != 0, 'bad trailer should fail'

        # .skim append
        skim = os.path.join(tmp, 'app.skim')
        built = subprocess.run([SKI, 'image', 'build', app, '-o', skim], text=True, capture_output=True)
        if built.returncode == 0 and os.path.exists(exe_rt):
            out = os.path.join(tmp, 'app-skim.exe')
            run([SKI, 'embed', 'append', skim, '--runtime', exe_rt, '-o', out])
            proc = subprocess.run([out], text=True, capture_output=True)
            assert proc.returncode == 0, (proc.returncode, proc.stdout, proc.stderr)

        # dll append (matching profile)
        if app_dll:
            outdll = os.path.join(tmp, os.path.basename(app_dll))
            run([SKI, 'embed', 'append', skie, '--runtime', app_dll, '-o', outdll])
            load_and_check(outdll, expect_ok=True)

        # profile mismatch rejection: app .skie + embed runtime
        if embed_dll and app_dll:
            outdll = os.path.join(tmp, 'mismatch-' + os.path.basename(embed_dll))
            run([SKI, 'embed', 'append', skie, '--runtime', embed_dll, '-o', outdll])
            load_and_check(outdll, expect_ok=False)

        # embed-profile runtime behavior: embed-profile image should load on embed runtime
        if embed_dll:
            skie_embed = os.path.join(tmp, 'app-embed.skie')
            # build with --profile=embed if supported
            res = subprocess.run([SKI, 'embed', 'build', '--profile=embed', app, '-o', skie_embed], text=True, capture_output=True)
            if res.returncode == 0:
                outdll = os.path.join(tmp, 'embed-' + os.path.basename(embed_dll))
                run([SKI, 'embed', 'append', skie_embed, '--runtime', embed_dll, '-o', outdll])
                load_and_check(outdll, expect_ok=True)
                # mismatch: embed image on app runtime
                if app_dll:
                    outdll2 = os.path.join(tmp, 'mismatch2-' + os.path.basename(app_dll))
                    run([SKI, 'embed', 'append', skie_embed, '--runtime', app_dll, '-o', outdll2])
                    load_and_check(outdll2, expect_ok=False)
    print('ok: embed append')

if __name__ == '__main__':
    main()
