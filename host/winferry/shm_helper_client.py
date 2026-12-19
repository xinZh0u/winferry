"""Client for the WinFerry shared-memory helper (SCM_RIGHTS receiver)."""
import array, os, socket, struct

DEFAULT_SOCKET = '/run/winferry/shm-helper.sock'


class HelperError(RuntimeError):
    pass


def request_memfd(qemu_pid: int, socket_path: str = DEFAULT_SOCKET, timeout: float = 5.0):
    """Ask the helper for the guest RAM memfd of qemu_pid. Returns (fd, size_bytes)."""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    try:
        s.connect(socket_path)
        s.sendall(f'GET {int(qemu_pid)}\n'.encode())
        fds = array.array('i')
        data, ancdata, flags, addr = s.recvmsg(8, socket.CMSG_SPACE(fds.itemsize))
        for cmsg_level, cmsg_type, cmsg_data in ancdata:
            if cmsg_level == socket.SOL_SOCKET and cmsg_type == socket.SCM_RIGHTS:
                fds.frombytes(cmsg_data[: len(cmsg_data) - (len(cmsg_data) % fds.itemsize)])
        if len(data) == 4 and not fds:
            code = struct.unpack('i', data)[0]
            raise HelperError(f'helper refused: {os.strerror(code)} (errno {code})')
        if len(data) != 8 or len(fds) != 1:
            raise HelperError(f'bad helper reply: data={data!r} fds={list(fds)}')
        size = struct.unpack('Q', data)[0]
        fd = fds[0]
        os.set_inheritable(fd, True)
        return fd, size
    finally:
        s.close()


if __name__ == '__main__':
    import sys
    pid = int(sys.argv[1])
    sock = sys.argv[2] if len(sys.argv) > 2 else DEFAULT_SOCKET
    fd, size = request_memfd(pid, sock)
    print(f'fd={fd} size={size}')
