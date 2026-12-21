"""WinFerry shared-memory protocol helpers (Python mirror of protocol/winferry_protocol.h)."""
import mmap
import os
import struct

# ---- constants mirrored from winferry_protocol.h ----
WF_PROTO_MAGIC_CTL = b'WFCTL001'
WF_PROTO_MAGIC_BUF = b'WFBUF001'
WF_PROTO_VERSION = 1
WF_PAGE_SIZE = 4096
WF_AWE_SIZE_MB = 64
WF_AWE_SIZE_BYTES = WF_AWE_SIZE_MB * 1024 * 1024
WF_AWE_TOTAL_PAGES = WF_AWE_SIZE_BYTES // WF_PAGE_SIZE

WF_CTL_OFF = 0
WF_EVT_OFF = 4096
WF_EVT_CAP = 256
WF_EVT_SIZE = 320
WF_CMD_OFF = 90112
WF_CMD_CAP = 256
WF_CMD_SIZE = 64
WF_INPUT_OFF = 110592
WF_INPUT_CAP = 1024
WF_INPUT_SIZE = 48
WF_FRAME_OFF = 163840
WF_FRAME_CAP = 256
WF_FRAME_SIZE = 128
WF_DATA_OFF = 1048576
WF_DATA_SIZE = 48 * 1024 * 1024
WF_CLIP_OFF = 50 * 1024 * 1024
WF_CLIP_SIZE = 1 * 1024 * 1024

WF_CTL_EVT_HEAD = 64
WF_CTL_EVT_TAIL = 128
WF_CTL_CMD_HEAD = 192
WF_CTL_CMD_TAIL = 256
WF_CTL_INPUT_HEAD = 320
WF_CTL_INPUT_TAIL = 384
WF_CTL_FRAME_HEAD = 448
WF_CTL_FRAME_TAIL = 512
WF_CTL_DATA_HEAD = 576
WF_CTL_DATA_TAIL = 640
WF_CTL_HEARTBEAT_MS = 704
WF_CTL_AGENT_PID = 768
WF_CTL_SESSION_STATE = 832
WF_CTL_SESSION_NAME = 896
WF_CTL_CLIP_SEQ = 928
WF_CTL_CLIP_LEN = 992
WF_CTL_CLIP_SOURCE = 1056

WF_EVT_WINDOW_ADD = 1
WF_EVT_WINDOW_UPDATE = 2
WF_EVT_WINDOW_REMOVE = 3

WF_EVTF_VISIBLE = 0x1
WF_EVTF_MINIMIZED = 0x2
WF_EVTF_MAXIMIZED = 0x4
WF_EVTF_TOOLWINDOW = 0x8
WF_EVTF_POPUP = 0x10
WF_EVTF_CAPTURE_FAIL = 0x80000000

WF_CMD_CAPTURE_START = 1
WF_CMD_CAPTURE_STOP = 2
WF_CMD_WINDOW_CLOSE = 3
WF_CMD_WINDOW_MINIMIZE = 4
WF_CMD_WINDOW_FOCUS = 5
WF_CMD_WINDOW_SET_RECT = 6
WF_CMD_WINDOW_RESTORE = 8
WF_CMD_WINDOW_MAXIMIZE = 9
WF_CMD_HELLO = 7

WF_INPUT_KEY = 1
WF_INPUT_TEXT = 2
WF_INPUT_MOUSE_MOVE = 3
WF_INPUT_MOUSE_BUTTON = 4
WF_INPUT_MOUSE_WHEEL = 5
WF_INPUT_FOCUS = 6
WF_INPUTF_KEYUP = 0x1
WF_INPUTF_EXTENDED = 0x2
WF_INPUTF_BUTTON_DOWN = 0x4

WF_FRAME_FULL = 1
WF_FMT_BGRA8 = 1

# struct formats
EVT_FMT = struct.Struct('<IIQII8iI4i184s52s8s')
CMD_FMT = struct.Struct('<IIQiiii8I')
INPUT_FMT = struct.Struct('<IIQiiii4I')
FRAME_FMT = struct.Struct('<IIQIIIIIII8iQiiii4i12s')
assert EVT_FMT.size == WF_EVT_SIZE, EVT_FMT.size
assert CMD_FMT.size == WF_CMD_SIZE, CMD_FMT.size
assert INPUT_FMT.size == WF_INPUT_SIZE, INPUT_FMT.size
assert FRAME_FMT.size == WF_FRAME_SIZE, FRAME_FMT.size


def pack_event(type_, flags, window_id, pid, rect, client, dpi, title, cls, caret=(0, 0, 0, 0), reserved=0):
    title_b = title.encode('utf-8', 'replace')[:183]
    cls_b = cls.encode('utf-8', 'replace')[:51]
    return EVT_FMT.pack(type_, flags, window_id, pid, reserved,
                        rect[0], rect[1], rect[2], rect[3],
                        client[0], client[1], client[2], client[3],
                        dpi,
                        int(caret[0]), int(caret[1]), int(caret[2]), int(caret[3]),
                        title_b, cls_b, b'\0' * 8)


def unpack_event(data):
    v = EVT_FMT.unpack(data)
    title = v[18].split(b'\0', 1)[0].decode('utf-8', 'replace')
    cls = v[19].split(b'\0', 1)[0].decode('utf-8', 'replace')
    return dict(type=v[0], flags=v[1], window_id=v[2], pid=v[3], reserved=v[4],
                rect=v[5:9], client=v[9:13], dpi=v[13],
                caret=v[14:18], title=title, cls=cls)


def pack_command(type_, window_id, a=0, b=0, c=0, d=0, flags=0):
    return CMD_FMT.pack(type_, flags, window_id, a, b, c, d, *([0] * 8))


def pack_input(type_, flags, window_id, a=0, b=0, c=0, d=0):
    return INPUT_FMT.pack(type_, flags, window_id, a, b, c, d, *([0] * 4))


def pack_input_text(window_id, text: str):
    """TEXT events carry up to 32 bytes of UTF-16LE in the 8 trailing uint32 fields (offsets 16..48)."""
    raw = text.encode('utf-16-le')
    out = []
    step = 32
    for i in range(0, len(raw), step):
        chunk = raw[i:i + step]
        if len(chunk) % 2:
            chunk += b'\0'
        chunk = chunk.ljust(step, b'\0')
        vals = struct.unpack('<4i4I', chunk)
        out.append(INPUT_FMT.pack(WF_INPUT_TEXT, 0, window_id, *vals))
    return out


def pack_frame_desc(type_, fmt, window_id, seq, width, height, content_w, content_h,
                    data_off, data_len, rect, client, timestamp_ms, vis_x=0, vis_y=0, tex_x=0, tex_y=0,
                    def_rect=None):
    if def_rect is None:
        def_rect = client
    return FRAME_FMT.pack(type_, fmt, window_id, seq, width, height, content_w, content_h,
                          data_off, data_len,
                          rect[0], rect[1], rect[2], rect[3],
                          client[0], client[1], client[2], client[3],
                          timestamp_ms, vis_x, vis_y, tex_x, tex_y,
                          def_rect[0], def_rect[1], def_rect[2], def_rect[3], b'\0' * 12)


def unpack_frame_desc(data):
    v = FRAME_FMT.unpack(data)
    return dict(type=v[0], fmt=v[1], window_id=v[2], seq=v[3], width=v[4], height=v[5],
                content_w=v[6], content_h=v[7], data_off=v[8], data_len=v[9],
                rect=v[10:14], client=v[14:18], timestamp_ms=v[18],
                vis_x=v[19], vis_y=v[20], tex_x=v[21], tex_y=v[22],
                def_rect=v[23:27])


# q35 guest RAM layout for this VM (12 GiB total): 2 GiB below the 4 GiB PCI MMIO hole and
# 10 GiB above 4 GiB.  Windows AWE PFNs are guest-physical page numbers; the QEMU memfd stores
# RAM sequentially, so guest physical addresses >= 4 GiB map to file_offset = phys - 4 GiB + 2 GiB.
BELOW_4G_SIZE = 2 * 1024 * 1024 * 1024
ABOVE_4G_BASE = 4 * 1024 * 1024 * 1024


def guest_phys_to_memfd_offset(phys: int) -> int:
    if phys < BELOW_4G_SIZE:
        return phys
    if phys >= ABOVE_4G_BASE:
        return phys - ABOVE_4G_BASE + BELOW_4G_SIZE
    raise ValueError(f'guest physical address {phys:#x} is inside the PCI MMIO hole')


class GuestMemory:
    """Maps the QEMU guest RAM memfd and translates AWE buffer offsets via the agent's PFN table."""

    def __init__(self, memfd: int, size: int, pfns):
        self.fd = memfd
        self.size = size
        self.pfns = pfns
        self.mm = mmap.mmap(memfd, size, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
        self.page_off = [guest_phys_to_memfd_offset(p * WF_PAGE_SIZE) for p in pfns]

    def close(self):
        try:
            self.mm.close()
        finally:
            try:
                os.close(self.fd)
            except OSError:
                pass

    def phys(self, page_index, in_page=0):
        return self.page_off[page_index] + in_page

    def read(self, off, n):
        out = bytearray(n)
        pos = 0
        while pos < n:
            cur = off + pos
            pi, ip = divmod(cur, WF_PAGE_SIZE)
            chunk = min(n - pos, WF_PAGE_SIZE - ip)
            p = self.page_off[pi]
            out[pos:pos + chunk] = self.mm[p + ip:p + ip + chunk]
            pos += chunk
        return bytes(out)

    def write(self, off, data):
        mv = memoryview(data)
        pos = 0
        n = len(mv)
        while pos < n:
            cur = off + pos
            pi, ip = divmod(cur, WF_PAGE_SIZE)
            chunk = min(n - pos, WF_PAGE_SIZE - ip)
            p = self.page_off[pi]
            self.mm[p + ip:p + ip + chunk] = mv[pos:pos + chunk]
            pos += chunk

    def u64(self, off):
        return struct.unpack_from('<Q', self.read(off, 8))[0]

    def set_u64(self, off, val):
        self.write(off, struct.pack('<Q', val))

    # ---- control block fields ----
    def ctl_u64(self, off):
        return struct.unpack_from('<Q', self.mm, self.phys(0, off))[0]

    def ctl_set_u64(self, off, val):
        struct.pack_into('<Q', self.mm, self.phys(0, off), val)

    def ctl_u32(self, off):
        return struct.unpack_from('<I', self.mm, self.phys(0, off))[0]

    def ctl_set_u32(self, off, val):
        struct.pack_into('<I', self.mm, self.phys(0, off), val)

    def ctl_header(self):
        h = self.read(0, 64)
        vals = struct.unpack_from('<IIIIIIIIIIIIII', h, 8)
        keys = ['version','page_size','total_pages','buffer_id','evt_off','evt_cap','cmd_off','cmd_cap',
                'input_off','input_cap','frame_off','frame_cap','data_off','data_size']
        d = dict(magic=h[:8])
        d.update(zip(keys, vals))
        return d
