#!/usr/bin/env python3
import os, subprocess, sys, tempfile, ctypes, shutil

SKI = os.path.abspath(sys.argv[1])
REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))

def run(args, cwd=None):
    proc = subprocess.run(args, cwd=cwd, text=True, capture_output=True)
    if proc.returncode != 0:
        raise AssertionError(f"cmd failed: {args}\n{proc.stdout}\n{proc.stderr}")
    return proc

def main():
    with tempfile.TemporaryDirectory() as tmp:
        app = os.path.join(tmp, 'app.ski')
        open(app,'w').write('let x = 1;\n')
        skie = os.path.join(tmp, 'app.skie')
        run([SKI, 'embed', 'build', app, '-o', skie])
        # exe append
        exe_rt = os.path.join(os.path.dirname(SKI), 'ski_bytecode_runtime.exe' if os.name=='nt' else 'ski_bytecode_runtime')
        if os.path.exists(exe_rt):
            out = os.path.join(tmp, 'app.exe')
            run([SKI, 'embed', 'append', skie, '--runtime', exe_rt, '-o', out])
            proc = subprocess.run([out], text=True, capture_output=True)
            assert proc.returncode == 0, (proc.returncode, proc.stdout, proc.stderr)
        # dll append
        dll_name = None
        for n in os.listdir(os.path.dirname(SKI)):
            if n.startswith('libski_embed_bytecode_runtime-') and n.endswith('.dll'):
                dll_name = n; break
            if n.startswith('libski_embed_bytecode_runtime-') and n.endswith('.so'):
                dll_name = n; break
            if n.startswith('libski_embed_bytecode_runtime-') and n.endswith('.dylib'):
                dll_name = n; break
        if dll_name:
            dll_rt = os.path.join(os.path.dirname(SKI), dll_name)
            outdll = os.path.join(tmp, dll_name)
            run([SKI, 'embed', 'append', skie, '--runtime', dll_rt, '-o', outdll])
            lib = ctypes.CDLL(outdll)
            lib.ski_engine_new.restype = ctypes.c_void_p
            lib.ski_engine_new.argtypes = [ctypes.c_void_p]
            engine = lib.ski_engine_new(None)
            assert engine, 'engine is null'
            lib.ski_engine_free.argtypes = [ctypes.c_void_p]
            lib.ski_engine_free.restype = None
            lib.ski_engine_free(engine)
            if os.name == 'nt':
                kernel32 = ctypes.WinDLL('kernel32', use_last_error=True)
                kernel32.FreeLibrary.argtypes = [ctypes.c_void_p]
                kernel32.FreeLibrary(lib._handle)
            else:
                # best-effort unload for tempdir cleanup
                try:
                    libdl = ctypes.CDLL('libdl.so.2')
                except OSError:
                    libdl = ctypes.CDLL('libc.so.6')
                libdl.dlclose.argtypes = [ctypes.c_void_p]
                libdl.dlclose(lib._handle)
    print('ok: embed append')

if __name__ == '__main__':
    main()
