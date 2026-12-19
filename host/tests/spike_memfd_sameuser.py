#!/usr/bin/env python3
"""Phase-0 spike: map a same-user QEMU's memory-backend-memfd via /proc/<pid>/fd and verify
the host mapping is the same memory as guest physical RAM (checked via QMP HMP xp)."""
import json, mmap, os, socket, subprocess, sys, tempfile, time

RUNDIR = tempfile.mkdtemp(prefix='wf-memfd-')
SOCK = os.path.join(RUNDIR, 'qmp.sock')
PIDFILE = os.path.join(RUNDIR, 'qemu.pid')
MEM_MIB = 64
PATTERN_OFF = 0x100000

cmd = [
    'qemu-system-x86_64',
    '-machine', 'q35,accel=kvm',
    '-m', str(MEM_MIB),
    '-object', f'memory-backend-memfd,id=mem0,size={MEM_MIB}M,share=on',
    '-machine', 'memory-backend=mem0',
    '-display', 'none', '-nodefaults', '-S',
    '-qmp', f'unix:{SOCK},server=on,wait=off',
    '-pidfile', PIDFILE,
]
print('launch:', ' '.join(cmd))
p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
try:
    for _ in range(50):
        if os.path.exists(SOCK) and os.path.exists(PIDFILE) and open(PIDFILE).read().strip():
            break
        time.sleep(0.1)
    pid = int(open(PIDFILE).read().strip())
    print('qemu pid', pid, 'uid', os.getuid())

    # find memfd in /proc/<pid>/fd
    fds = []
    for name in os.listdir(f'/proc/{pid}/fd'):
        try:
            link = os.readlink(f'/proc/{pid}/fd/{name}')
        except OSError:
            continue
        if 'memfd' in link or link == '/memfd:pc.ram (deleted)' or 'memfd:' in link:
            try:
                size = os.fstat(os.open(f'/proc/{pid}/fd/{name}', os.O_RDWR)).st_size
            except OSError as e:
                size = -1
            fds.append((name, link, size))
    print('memfd candidates:', fds)
    assert fds, 'no memfd fd found'
    name, link, size = max(fds, key=lambda x: x[2])
    assert size == MEM_MIB * 1024 * 1024, (size, MEM_MIB * 1024 * 1024)

    fd = os.open(f'/proc/{pid}/fd/{name}', os.O_RDWR)
    mm = mmap.mmap(fd, size, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
    pat = bytes.fromhex('57494e4645525259') + bytes(range(8))  # "WINFERRY" + 0..7
    mm[PATTERN_OFF:PATTERN_OFF + len(pat)] = pat
    mm.flush()
    print('wrote pattern to mmap offset', hex(PATTERN_OFF), pat.hex())

    # QMP query via HMP xp: read guest physical memory at 0x100000
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(SOCK)
    s.settimeout(5)
    buf = b''
    def recv_line():
        global buf
        while b'\n' not in buf:
            buf += s.recv(65536)
        line, _, buf = buf.partition(b'\n')
        return json.loads(line)
    recv_line()  # greeting
    s.sendall(b'{"execute":"qmp_capabilities"}\n'); recv_line()
    s.sendall(json.dumps({'execute': 'human-monitor-command',
                          'arguments': {'command-line': f'xp /16bx {PATTERN_OFF:#x}'}}).encode() + b'\n')
    rep = recv_line()
    print('QMP xp result:')
    print(rep.get('return', rep))
    expected_hex = ' '.join(f'{b:02x}' for b in pat[:8])
    out = rep.get('return', '')
    ok = expected_hex.replace(' ', '') in out.replace(' ', '').replace('\n', '').replace(':', '')
    # more robust parse: extract hex byte tokens from xp line
    tokens = [t[2:] for t in out.replace(':', ' ').split() if t.startswith('0x') and len(t) == 4 and all(c in '0123456789abcdefABCDEF' for c in t[2:])]
    got = ''.join(t.lower() for t in tokens)
    print('expected first 8 bytes:', pat[:8].hex())
    print('QMP memory bytes:       ', got[:16])
    ok = got.startswith(pat[:8].hex())
    print('RESULT:', 'PASS' if ok else 'FAIL')
    s.close()
    mm.close()
    os.close(fd)
    sys.exit(0 if ok else 1)
finally:
    p.terminate()
    try:
        p.wait(timeout=3)
    except subprocess.TimeoutExpired:
        p.kill()
