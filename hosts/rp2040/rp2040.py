"""Compile a SofiaScript program (.sf -> .sfc) and upload/run it on an RP2040 board over USB CDC.

Usage:
    python rp2040.py [--port COM3] main.sf           compile, upload to Flash A/B slot, run & monitor
    python rp2040.py --sim [--flash f.bin] main.sf   run against local PC RP2040 simulator (sim_rp2040)
    python rp2040.py --status [--json]               check RP2040 USB connection (Sofia CDC / BOOTSEL)
    python rp2040.py --flash-uf2 [--uf2 FILE] [--json] flash sofia-rp2040.uf2 to RP2040 over USB
    python rp2040.py --bootsel [--port COM3]         reboot connected Sofia RP2040 into BOOTSEL mode
    python rp2040.py --info [--port COM3 | --sim]    query board INFO & firmware limits
    python rp2040.py --stop [--port COM3 | --sim]    interrupt running script on board
    python rp2040.py --erase [--port COM3 | --sim]   erase Flash bytecode slots
    python rp2040.py --ports                         list detected serial COM ports
    python rp2040.py --hostlist FILE                 write hostlist.txt to FILE (IDE completion/compiler)

Single COM port owner: IDE invokes rp2040.py as the host process so Windows never sees
two processes contesting the same COM port. Uses pyserial if installed, or a built-in
Windows Win32 ctypes COM port fallback with zero external dependencies.
"""
import ctypes
import json
import os
import shutil
import signal
import string
import struct
import subprocess
import sys
import tempfile
import time
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))

# Protocol constants (must match firmware/rp_proto.h)
PKT_HELLO          = 0x01
PKT_INFO           = 0x02
PKT_GET_HOSTLIST   = 0x03
PKT_HOSTLIST_CHUNK = 0x04
PKT_STOP           = 0x05
PKT_UPLOAD_BEGIN   = 0x06
PKT_UPLOAD_CHUNK   = 0x07
PKT_UPLOAD_COMMIT  = 0x08
PKT_RUN            = 0x09
PKT_ERASE_SLOT     = 0x0A
PKT_BOOTSEL        = 0x0B
PKT_ACK            = 0x10
PKT_NACK           = 0x11
PKT_STDOUT         = 0x20
PKT_STATUS         = 0x21
PKT_ERROR          = 0x22

STATE_NAMES = {0: 'IDLE', 1: 'RUNNING', 2: 'OOM', 3: 'ERROR', 4: 'SAFE'}
ERR_NAMES = {1: 'RUNTIME_ERROR', 2: 'STOPPED', 3: 'LOAD_OOM', 4: 'HARDFAULT', 5: 'UPLOAD_ERROR'}

SLOT_FLAG_AUTORUN = 1
CHUNK_DATA_MAX = 480


def _find_core():
    env = os.environ.get('SOFIA_SCRIPT_DIR')
    if env:
        return os.path.normpath(env)
    d = HERE
    for _ in range(6):
        d = os.path.dirname(d)
        for cand in (os.path.join(d, 'sofia-script'), d):
            if os.path.isdir(os.path.join(cand, '1-bytecode')):
                return os.path.normpath(cand)
    return os.path.normpath(os.path.join(HERE, '..', '..', '..', 'sofia-script'))


SOFIA = _find_core()
COMPILER = os.path.join(SOFIA, '1-bytecode', 'run.py')
SIM_EXE = os.path.join(HERE, 'build', 'sim_rp2040' + ('.exe' if os.name == 'nt' else ''))
DEFAULT_HOSTLIST = os.path.join(HERE, 'hostlist.txt')
DEFAULT_UF2 = os.path.join(HERE, 'build', 'sofia-rp2040.uf2')


# ---------------- COBS & Frame Codec ----------------

def cobs_encode(data: bytes) -> bytes:
    out = bytearray()
    code_idx = 0
    out.append(0)
    code = 1
    for b in data:
        if b == 0:
            out[code_idx] = code
            code = 1
            code_idx = len(out)
            out.append(0)
        else:
            out.append(b)
            code += 1
            if code == 0xFF:
                out[code_idx] = code
                code = 1
                code_idx = len(out)
                out.append(0)
    out[code_idx] = code
    return bytes(out)


def cobs_decode(data: bytes) -> bytes:
    if not data:
        raise ValueError('empty COBS frame')
    out = bytearray()
    i = 0
    n = len(data)
    while i < n:
        code = data[i]
        i += 1
        if code == 0 or i + (code - 1) > n:
            raise ValueError('malformed COBS frame')
        out.extend(data[i:i + code - 1])
        i += code - 1
        if code < 0xFF and i < n:
            out.append(0)
    return bytes(out)


def encode_frame(pkt_type: int, seq: int, payload: bytes = b'') -> bytes:
    hdr = struct.pack('<BBH', pkt_type, seq & 0xFF, len(payload))
    body = hdr + payload
    crc = zlib.crc32(body) & 0xFFFFFFFF
    raw = body + struct.pack('<I', crc)
    return cobs_encode(raw) + b'\x00'


def decode_frame(cobs_bytes: bytes):
    raw = cobs_decode(cobs_bytes)
    if len(raw) < 8:
        raise ValueError('short frame')
    pkt_type, seq, plen = struct.unpack('<BBH', raw[:4])
    if plen + 8 != len(raw):
        raise ValueError('frame length mismatch')
    got_crc = struct.unpack('<I', raw[4 + plen:8 + plen])[0]
    calc_crc = zlib.crc32(raw[:4 + plen]) & 0xFFFFFFFF
    if got_crc != calc_crc:
        raise ValueError(f'frame CRC mismatch (got 0x{got_crc:08X}, calc 0x{calc_crc:08X})')
    return pkt_type, seq, raw[4:4 + plen]


# ---------------- Serial Transports ----------------

def list_serial_ports():
    """Return list of (port_name, description) tuples."""
    try:
        import serial.tools.list_ports as lp
        return [(p.device, p.description or '') for p in lp.comports()]
    except ImportError:
        pass
    ports = []
    if os.name == 'nt':
        try:
            import winreg
            key = winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r'HARDWARE\DEVICEMAP\SERIALCOMM')
            idx = 0
            while True:
                try:
                    name, val, _ = winreg.EnumValue(key, idx)
                    ports.append((str(val), str(name)))
                    idx += 1
                except OSError:
                    break
            winreg.CloseKey(key)
        except OSError:
            pass
    return sorted(ports)


def find_bootsel_drives():
    """Detect mounted RP2040 BOOTSEL UF2 mass-storage drives (INFO_UF2.TXT containing RP2040 / RPI-RP2)."""
    found = []
    candidates = []
    if os.name == 'nt':
        mask = ctypes.windll.kernel32.GetLogicalDrives()
        for idx, letter in enumerate(string.ascii_uppercase):
            if not (mask & (1 << idx)):
                continue
            root = f'{letter}:\\'
            dtype = ctypes.windll.kernel32.GetDriveTypeW(root)
            if dtype in (2, 3):  # DRIVE_REMOVABLE (2) or DRIVE_FIXED (3, some USB bridges)
                candidates.append(root)
    else:
        for base in ('/media', '/mnt', '/Volumes'):
            if os.path.isdir(base):
                for entry in os.listdir(base):
                    p = os.path.join(base, entry)
                    if os.path.isdir(p):
                        candidates.append(p)
                        for sub in os.listdir(p) if base == '/media' else []:
                            sp = os.path.join(p, sub)
                            if os.path.isdir(sp):
                                candidates.append(sp)

    for root in candidates:
        info_file = os.path.join(root, 'INFO_UF2.TXT')
        try:
            if not os.path.isfile(info_file):
                continue
            with open(info_file, 'r', encoding='utf-8', errors='replace') as f:
                text = f.read(1024)
            upper = text.upper()
            if 'RP2040' in upper or 'RPI-RP2' in upper or 'PICO' in upper:
                found.append({
                    'drive': root,
                    'info_uf2': text.strip(),
                })
        except OSError:
            continue
    return found


def probe_sofia_port(port: str, timeout: float = 0.45):
    """Try opening `port` and sending PKT_HELLO. Returns info dict if Sofia RP2040 responds, else None."""
    tx = None
    try:
        try:
            import serial  # noqa: F401
            tx = PySerialTransport(port, timeout=0.05)
        except ImportError:
            if os.name != 'nt':
                return None
            tx = Win32SerialTransport(port, timeout=0.05)
        client = Rp2040Client(tx)
        seq = client.send(PKT_HELLO)
        _, _, p = client.wait_for({PKT_INFO}, seq=seq, timeout=timeout)
        if len(p) < 44:
            return None
        sfc_ver, state, slot = struct.unpack('<HBb', p[0:4])
        vm_pool, max_loadable, slot_max, host_hash, fault_pc, fault_lr = struct.unpack('<IIIIII', p[4:28])
        board_id = p[28:44].decode('ascii', errors='replace')
        fw_ver = p[44:].decode('utf-8', errors='replace')
        return {
            'port': port,
            'sfc_format_ver': sfc_ver,
            'state': STATE_NAMES.get(state, str(state)),
            'active_slot': slot,
            'vm_pool_bytes': vm_pool,
            'max_loadable_sfc_bytes': max_loadable,
            'slot_max_bytes': slot_max,
            'host_api_hash': host_hash,
            'fault_pc': fault_pc,
            'fault_lr': fault_lr,
            'board_id': board_id,
            'fw_version': fw_ver,
        }
    except Exception:
        return None
    finally:
        if tx is not None:
            try:
                tx.close()
            except Exception:
                pass


def detect_rp2040_status(preferred_port: str = None, uf2_path: str = None):
    """Inspect USB for RP2040 in Sofia CDC mode, BOOTSEL UF2 drive mode, or disconnected."""
    uf2_file = uf2_path or DEFAULT_UF2
    uf2_exists = os.path.isfile(uf2_file)
    uf2_size = os.path.getsize(uf2_file) if uf2_exists else 0

    bootsel = find_bootsel_drives()
    ports = list_serial_ports()

    # Check preferred port first, then USB/Pico-looking ports (skip Bluetooth virtual modems)
    usb_ports = []
    ordered = []
    if preferred_port:
        ordered.append(preferred_port)
    for dev, desc in ports:
        dl = desc.lower()
        if 'bthmodem' in dl or 'bluetooth' in dl:
            continue
        usb_ports.append((dev, desc))
        if dev not in ordered and any(k in dl for k in ('pico', 'rp2040', 'sofia', 'usbser', 'usb serial')):
            ordered.append(dev)
    for dev, _ in usb_ports:
        if dev not in ordered:
            ordered.append(dev)

    sofia_info = None
    for dev in ordered:
        info = probe_sofia_port(dev)
        if info is not None:
            sofia_info = info
            break

    base = {
        'uf2_path': uf2_file,
        'uf2_ready': uf2_exists,
        'uf2_size': uf2_size,
        'ports': [{'port': d, 'description': desc} for d, desc in usb_ports],
        'bootsel_drives': bootsel,
    }
    if sofia_info is not None:
        base.update({
            'status': 'sofia',
            'connected': True,
            'port': sofia_info['port'],
            'info': sofia_info,
            'message': f"RP2040 Sofia 펌웨어 연결됨 ({sofia_info['port']}, fw {sofia_info['fw_version']}, 상태: {sofia_info['state']})",
        })
        return base
    if bootsel:
        drv = bootsel[0]['drive']
        base.update({
            'status': 'bootsel',
            'connected': True,
            'drive': drv,
            'info_uf2': bootsel[0]['info_uf2'],
            'message': f"RP2040 BOOTSEL 드라이브 감지됨 ({drv}) — Sofia 펌웨어(.uf2)를 저장할 수 있습니다.",
        })
        return base
    if usb_ports:
        base.update({
            'status': 'serial_other',
            'connected': False,
            'message': f"USB 시리얼 포트({', '.join(d for d, _ in usb_ports)})가 감지되었지만 Sofia 펌웨어 응답이 없습니다. BOOTSEL 모드로 펌웨어를 저장해 주세요.",
        })
        return base
    base.update({
        'status': 'disconnected',
        'connected': False,
        'message': "연결된 RP2040 보드가 없습니다. USB로 연결하거나 BOOTSEL 버튼을 누른 채 연결해 주세요.",
    })
    return base


def flash_uf2_to_rp2040(uf2_path: str = None, preferred_port: str = None):
    """Flash sofia-rp2040.uf2 onto RP2040 (auto-reboots Sofia firmware into BOOTSEL if needed)."""
    uf2_file = uf2_path or DEFAULT_UF2
    if not os.path.isfile(uf2_file):
        return {
            'ok': False,
            'stage': 'no_uf2',
            'uf2_path': uf2_file,
            'message': f"펌웨어 파일이 없습니다: {uf2_file}\n먼저 python build.py --uf2 로 펌웨어를 빌드해 주세요.",
        }

    bootsel = find_bootsel_drives()
    rebooted_from_sofia = False

    if not bootsel:
        # Check if board is currently running Sofia firmware; if so, reboot it into BOOTSEL over USB
        st = detect_rp2040_status(preferred_port=preferred_port, uf2_path=uf2_file)
        if st['status'] == 'sofia':
            port = st['port']
            tx = None
            try:
                tx = open_transport(port=port)
                client = Rp2040Client(tx)
                seq = client.send(PKT_BOOTSEL)
                try:
                    client.wait_for({PKT_ACK}, seq=seq, timeout=1.5)
                except TimeoutError:
                    pass
                rebooted_from_sofia = True
            except Exception:
                pass
            finally:
                if tx is not None:
                    try:
                        tx.close()
                    except Exception:
                        pass
            if rebooted_from_sofia:
                deadline = time.monotonic() + 8.0
                while time.monotonic() < deadline:
                    bootsel = find_bootsel_drives()
                    if bootsel:
                        break
                    time.sleep(0.25)

    if not bootsel:
        return {
            'ok': False,
            'stage': 'need_bootsel',
            'uf2_path': uf2_file,
            'message': (
                "RP2040 BOOTSEL 드라이브(RPI-RP2)를 찾지 못했습니다.\n"
                "1) RP2040의 BOOTSEL 버튼을 누른 상태에서 USB 케이블을 연결해 주세요.\n"
                "2) RPI-RP2 드라이브가 나타나면 다시 [펌웨어 저장]을 눌러 주세요."
            ),
        }

    drive = bootsel[0]['drive']
    uf2_size = os.path.getsize(uf2_file)
    dst = os.path.join(drive, os.path.basename(uf2_file))
    try:
        with open(uf2_file, 'rb') as src_f, open(dst, 'wb') as dst_f:
            shutil.copyfileobj(src_f, dst_f, length=64 * 1024)
            dst_f.flush()
            try:
                os.fsync(dst_f.fileno())
            except OSError:
                pass
    except OSError as e:
        return {
            'ok': False,
            'stage': 'copy_failed',
            'drive': drive,
            'message': f"펌웨어 복사 실패 ({dst}): {e}",
        }

    # Wait up to 8s for RP2040 to reboot out of BOOTSEL and enumerate as Sofia USB CDC
    deadline = time.monotonic() + 8.0
    sofia_info = None
    time.sleep(1.0)
    while time.monotonic() < deadline:
        st = detect_rp2040_status(uf2_path=uf2_file)
        if st['status'] == 'sofia':
            sofia_info = st['info']
            break
        time.sleep(0.35)

    if sofia_info is not None:
        return {
            'ok': True,
            'stage': 'ready',
            'drive': drive,
            'uf2_size': uf2_size,
            'port': sofia_info['port'],
            'info': sofia_info,
            'message': f"Sofia 펌웨어 저장 완료! ({uf2_size:,} bytes → {drive}, 재부팅 후 {sofia_info['port']} 연결 확인)",
        }
    return {
        'ok': True,
        'stage': 'copied_waiting_usb',
        'drive': drive,
        'uf2_size': uf2_size,
        'message': f"Sofia 펌웨어 복사 완료 ({uf2_size:,} bytes → {drive}). 보드 재부팅 중입니다 — 잠시 후 [연결 확인]을 눌러 주세요.",
    }


class Win32SerialTransport:
    """Zero-dependency Windows COM port transport via kernel32 ctypes."""

    def __init__(self, port: str, baud: int = 115200, timeout: float = 0.05):
        k32 = ctypes.windll.kernel32
        self._k32 = k32
        dev = port if port.startswith('\\\\.\\') else f'\\\\.\\{port}'
        GENERIC_RW = 0xC0000000
        OPEN_EXISTING = 3
        h = k32.CreateFileW(dev, GENERIC_RW, 0, None, OPEN_EXISTING, 0, None)
        if h in (0, -1, 0xFFFFFFFF, 0xFFFFFFFFFFFFFFFF):
            raise OSError(f'Cannot open serial port {port} (Win32 error {ctypes.GetLastError()})')
        self._h = h

        class DCB(ctypes.Structure):
            _fields_ = [
                ('DCBlength', ctypes.c_uint32), ('BaudRate', ctypes.c_uint32),
                ('fBitFields', ctypes.c_uint32), ('wReserved', ctypes.c_uint16),
                ('XonLim', ctypes.c_uint16), ('XoffLim', ctypes.c_uint16),
                ('ByteSize', ctypes.c_uint8), ('Parity', ctypes.c_uint8),
                ('StopBits', ctypes.c_uint8), ('XonChar', ctypes.c_char),
                ('XoffChar', ctypes.c_char), ('ErrorChar', ctypes.c_char),
                ('EofChar', ctypes.c_char), ('EvtChar', ctypes.c_char),
                ('wReserved1', ctypes.c_uint16),
            ]

        class COMMTIMEOUTS(ctypes.Structure):
            _fields_ = [
                ('ReadIntervalTimeout', ctypes.c_uint32),
                ('ReadTotalTimeoutMultiplier', ctypes.c_uint32),
                ('ReadTotalTimeoutConstant', ctypes.c_uint32),
                ('WriteTotalTimeoutMultiplier', ctypes.c_uint32),
                ('WriteTotalTimeoutConstant', ctypes.c_uint32),
            ]

        dcb = DCB()
        dcb.DCBlength = ctypes.sizeof(DCB)
        k32.GetCommState(h, ctypes.byref(dcb))
        dcb.BaudRate = baud
        dcb.ByteSize = 8
        dcb.Parity = 0
        dcb.StopBits = 0
        # Enable binary mode + DTR (TinyUSB tud_cdc_connected() checks DTR!)
        dcb.fBitFields = (dcb.fBitFields & ~0x30) | 0x01 | 0x10
        k32.SetCommState(h, ctypes.byref(dcb))
        k32.EscapeCommFunction(h, 5)  # SETDTR
        k32.EscapeCommFunction(h, 3)  # SETRTS

        to = COMMTIMEOUTS()
        ms = max(1, int(timeout * 1000))
        to.ReadIntervalTimeout = ms
        to.ReadTotalTimeoutMultiplier = 0
        to.ReadTotalTimeoutConstant = ms
        to.WriteTotalTimeoutMultiplier = 0
        to.WriteTotalTimeoutConstant = 2000
        k32.SetCommTimeouts(h, ctypes.byref(to))
        k32.PurgeComm(h, 0x000F)

    def write(self, data: bytes):
        written = ctypes.c_uint32(0)
        ok = self._k32.WriteFile(self._h, data, len(data), ctypes.byref(written), None)
        if not ok:
            raise OSError(f'Serial write failed (Win32 error {ctypes.GetLastError()})')

    def read_some(self, max_bytes: int = 256) -> bytes:
        buf = ctypes.create_string_buffer(max_bytes)
        got = ctypes.c_uint32(0)
        ok = self._k32.ReadFile(self._h, buf, max_bytes, ctypes.byref(got), None)
        if not ok:
            return b''
        return buf.raw[:got.value]

    def close(self):
        if self._h is not None:
            self._k32.CloseHandle(self._h)
            self._h = None


class PySerialTransport:
    def __init__(self, port: str, baud: int = 115200, timeout: float = 0.05):
        import serial
        self._s = serial.Serial(port, baudrate=baud, timeout=timeout, dsrdtr=True)
        self._s.dtr = True
        self._s.reset_input_buffer()

    def write(self, data: bytes):
        self._s.write(data)
        self._s.flush()

    def read_some(self, max_bytes: int = 256) -> bytes:
        return self._s.read(max_bytes)

    def close(self):
        self._s.close()


class SimTransport:
    """Runs firmware/sim_rp2040 subprocess over binary pipes."""

    def __init__(self, flash_path: str = None):
        if not os.path.isfile(SIM_EXE):
            raise FileNotFoundError(f'Simulator not built: {SIM_EXE}. Run: python build.py')
        cmd = [SIM_EXE]
        if flash_path:
            cmd += ['--flash', flash_path]
        self._proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE)

    def write(self, data: bytes):
        self._proc.stdin.write(data)
        self._proc.stdin.flush()

    def read_some(self, max_bytes: int = 1) -> bytes:
        # Read 1 byte at a time so blocking pipe reads return immediately on frame end (0x00)
        b = self._proc.stdout.read(1)
        return b if b else b''

    def close(self):
        try:
            self._proc.stdin.close()
        except OSError:
            pass
        try:
            self._proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            self._proc.kill()


def open_transport(port: str = None, sim: bool = False, flash_path: str = None):
    if sim:
        return SimTransport(flash_path=flash_path)
    if not port:
        ports = [(d, desc) for d, desc in list_serial_ports()
                 if 'bthmodem' not in desc.lower() and 'bluetooth' not in desc.lower()]
        if not ports:
            bootsel = find_bootsel_drives()
            if bootsel:
                raise RuntimeError(
                    f"RP2040가 BOOTSEL 모드({bootsel[0]['drive']})에 있습니다. "
                    f"먼저 [펌웨어 저장]으로 sofia-rp2040.uf2를 보드에 저장해 주세요."
                )
            raise RuntimeError('연결된 RP2040 USB 시리얼 포트를 찾지 못했습니다. 보드를 연결하거나 --port COMx를 지정하세요.')
        # Prefer Pico / USB CDC looking ports, and probe for Sofia firmware when multiple USB ports exist
        chosen = None
        for dev, desc in ports:
            if probe_sofia_port(dev, timeout=0.45) is not None:
                chosen = dev
                break
        if chosen is None:
            chosen = ports[0][0]
            for dev, desc in ports:
                dl = desc.lower()
                if any(k in dl for k in ('pico', 'rp2040', 'sofia', 'usbser', 'usb serial')):
                    chosen = dev
                    break
        port = chosen
    try:
        import serial  # noqa: F401
        return PySerialTransport(port)
    except ImportError:
        if os.name == 'nt':
            return Win32SerialTransport(port)
        raise RuntimeError('pyserial is required on non-Windows platforms: pip install pyserial')


# ---------------- Protocol Client ----------------

class Rp2040Client:
    def __init__(self, transport):
        self.tx = transport
        self._seq = 1
        self._rxbuf = bytearray()
        self.stdout_cb = None
        self.error_cb = None
        self.status_cb = None

    def next_seq(self) -> int:
        s = self._seq
        self._seq = (self._seq + 1) & 0xFF
        return s

    def send(self, pkt_type: int, payload: bytes = b'') -> int:
        seq = self.next_seq()
        self.tx.write(encode_frame(pkt_type, seq, payload))
        return seq

    def recv_frame(self, timeout: float = 3.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if b'\x00' in self._rxbuf:
                idx = self._rxbuf.index(0)
                raw = bytes(self._rxbuf[:idx])
                del self._rxbuf[:idx + 1]
                if not raw:
                    continue
                try:
                    return decode_frame(raw)
                except ValueError:
                    continue
            chunk = self.tx.read_some(256)
            if chunk:
                self._rxbuf.extend(chunk)
            else:
                time.sleep(0.002)
        return None

    def _dispatch_async(self, pkt_type: int, payload: bytes):
        if pkt_type == PKT_STDOUT and len(payload) >= 1:
            flags = payload[0]
            text = payload[1:].decode('utf-8', errors='replace')
            if self.stdout_cb:
                self.stdout_cb(text, bool(flags & 1))
            else:
                sys.stdout.write(text)
                sys.stdout.flush()
        elif pkt_type == PKT_ERROR and len(payload) >= 1:
            kind = ERR_NAMES.get(payload[0], f'ERR({payload[0]})')
            msg = payload[1:].decode('utf-8', errors='replace')
            if self.error_cb:
                self.error_cb(kind, msg)
            else:
                print(f'[rp2040 {kind}] {msg}', file=sys.stderr, flush=True)
        elif pkt_type == PKT_STATUS and len(payload) >= 10:
            st = STATE_NAMES.get(payload[0], str(payload[0]))
            slot = struct.unpack('<b', payload[1:2])[0]
            mem_used, mem_peak = struct.unpack('<II', payload[2:10])
            msg = payload[10:].decode('utf-8', errors='replace')
            if self.status_cb:
                self.status_cb(st, slot, mem_used, mem_peak, msg)

    def wait_for(self, expect_types, seq: int = None, timeout: float = 5.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            rem = max(0.05, deadline - time.monotonic())
            fr = self.recv_frame(timeout=rem)
            if fr is None:
                break
            ptype, fseq, payload = fr
            if ptype in expect_types and (seq is None or fseq == seq):
                return ptype, fseq, payload
            self._dispatch_async(ptype, payload)
        raise TimeoutError(f'Timed out waiting for packet {expect_types}')

    def hello(self) -> dict:
        seq = self.send(PKT_HELLO)
        ptype, _, p = self.wait_for({PKT_INFO}, seq=seq, timeout=3.0)
        if len(p) < 44:
            raise RuntimeError('Malformed INFO packet')
        sfc_ver, state, slot = struct.unpack('<HBb', p[0:4])
        vm_pool, max_loadable, slot_max, host_hash, fault_pc, fault_lr = struct.unpack('<IIIIII', p[4:28])
        board_id = p[28:44].decode('ascii', errors='replace')
        fw_ver = p[44:].decode('utf-8', errors='replace')
        return {
            'sfc_format_ver': sfc_ver,
            'state': STATE_NAMES.get(state, str(state)),
            'active_slot': slot,
            'vm_pool_bytes': vm_pool,
            'max_loadable_sfc_bytes': max_loadable,
            'slot_max_bytes': slot_max,
            'host_api_hash': host_hash,
            'fault_pc': fault_pc,
            'fault_lr': fault_lr,
            'board_id': board_id,
            'fw_version': fw_ver,
        }

    def get_hostlist(self) -> str:
        seq = self.send(PKT_GET_HOSTLIST)
        buf = bytearray()
        total = None
        while True:
            _, _, p = self.wait_for({PKT_HOSTLIST_CHUNK}, seq=seq, timeout=3.0)
            off, tot = struct.unpack('<HH', p[:4])
            data = p[4:]
            if total is None:
                total = tot
                buf = bytearray(total)
            if total == 0:
                return ''
            buf[off:off + len(data)] = data
            if off + len(data) >= total:
                return buf.decode('utf-8')

    def stop(self):
        seq = self.send(PKT_STOP)
        ptype, _, p = self.wait_for({PKT_ACK, PKT_NACK}, seq=seq, timeout=4.0)
        if ptype == PKT_NACK:
            raise RuntimeError(f'STOP rejected: {p[2:].decode("utf-8", errors="replace")}')

    def erase(self, slot: int = -1):
        seq = self.send(PKT_ERASE_SLOT, struct.pack('<b', slot))
        ptype, _, p = self.wait_for({PKT_ACK, PKT_NACK}, seq=seq, timeout=5.0)
        if ptype == PKT_NACK:
            raise RuntimeError(f'ERASE rejected: {p[2:].decode("utf-8", errors="replace")}')

    def bootsel(self):
        seq = self.send(PKT_BOOTSEL)
        try:
            self.wait_for({PKT_ACK}, seq=seq, timeout=2.0)
        except TimeoutError:
            pass

    def upload_sfc(self, sfc_bytes: bytes, sfc_ver: int = 4, autorun: bool = True) -> int:
        crc = zlib.crc32(sfc_bytes) & 0xFFFFFFFF
        flags = SLOT_FLAG_AUTORUN if autorun else 0
        seq = self.send(PKT_UPLOAD_BEGIN, struct.pack('<IIHH', len(sfc_bytes), crc, sfc_ver, flags))
        ptype, _, p = self.wait_for({PKT_ACK, PKT_NACK}, seq=seq, timeout=5.0)
        if ptype == PKT_NACK:
            raise RuntimeError(f'UPLOAD_BEGIN rejected: {p[2:].decode("utf-8", errors="replace")}')

        off = 0
        total = len(sfc_bytes)
        while off < total:
            chunk = sfc_bytes[off:off + CHUNK_DATA_MAX]
            seq = self.send(PKT_UPLOAD_CHUNK, struct.pack('<I', off) + chunk)
            ptype, _, p = self.wait_for({PKT_ACK, PKT_NACK}, seq=seq, timeout=5.0)
            if ptype == PKT_NACK:
                raise RuntimeError(f'UPLOAD_CHUNK failed at {off}: {p[2:].decode("utf-8", errors="replace")}')
            off += len(chunk)

        seq = self.send(PKT_UPLOAD_COMMIT)
        ptype, _, p = self.wait_for({PKT_ACK, PKT_NACK}, seq=seq, timeout=5.0)
        if ptype == PKT_NACK:
            raise RuntimeError(f'UPLOAD_COMMIT failed: {p[2:].decode("utf-8", errors="replace")}')
        return p[1] if len(p) >= 2 else 0

    def run_slot(self, slot: int = -1) -> int:
        seq = self.send(PKT_RUN, struct.pack('<b', slot))
        ptype, _, p = self.wait_for({PKT_ACK, PKT_NACK}, seq=seq, timeout=5.0)
        if ptype == PKT_NACK:
            raise RuntimeError(f'RUN rejected: {p[2:].decode("utf-8", errors="replace")}')
        return p[1] if len(p) >= 2 else 0

    def monitor_until_idle(self, stop_on_sigint: bool = True) -> int:
        """Stream STDOUT/ERROR/STATUS until board leaves RUNNING state. Returns 0 on normal finish, 1 on error."""
        done = {'flag': False, 'rc': 0}

        def on_status(state, slot, mem_used, mem_peak, msg):
            if state in ('IDLE', 'ERROR', 'OOM', 'SAFE') and msg in ('finished', 'stopped', 'error'):
                done['flag'] = True
                if msg == 'error':
                    done['rc'] = 1

        self.status_cb = on_status
        prev_handler = None
        interrupted = {'yes': False}

        def handle_sigint(signum, frame):
            interrupted['yes'] = True

        if stop_on_sigint:
            prev_handler = signal.signal(signal.SIGINT, handle_sigint)
        try:
            while not done['flag']:
                if interrupted['yes']:
                    interrupted['yes'] = False
                    print('\n[rp2040] Interrupt requested — sending STOP...', file=sys.stderr, flush=True)
                    self.send(PKT_STOP)
                fr = self.recv_frame(timeout=0.1)
                if fr is None:
                    continue
                ptype, _, payload = fr
                self._dispatch_async(ptype, payload)
        finally:
            if prev_handler is not None:
                signal.signal(signal.SIGINT, prev_handler)
        return done['rc']


# ---------------- Compiler & CLI ----------------

def parse_sfc_header(sfc_bytes: bytes):
    if len(sfc_bytes) < 20 or sfc_bytes[:4] != b'\x1bSfc':
        raise RuntimeError('Compiled output is not a valid SofiaScript .sfc bytecode file')
    ver = struct.unpack('<H', sfc_bytes[4:6])[0]
    host_hash = struct.unpack('<I', sfc_bytes[8:12])[0]
    return ver, host_hash


def compile_sf(sf_path: str, hostlist_text: str) -> bytes:
    sf_abs = os.path.abspath(sf_path)
    root = os.path.dirname(sf_abs)
    build_dir = os.path.join(root, 'build')
    os.makedirs(build_dir, exist_ok=True)
    stem = os.path.splitext(os.path.basename(sf_abs))[0]
    sfc_path = os.path.join(build_dir, f'{stem}.sfc')
    hl_path = os.path.join(build_dir, 'rp2040.hostlist')
    with open(hl_path, 'w', encoding='utf-8', newline='\n') as f:
        f.write(hostlist_text)

    cmd = [sys.executable, '-X', 'utf8', COMPILER, '--host-list', hl_path, '--save', sfc_path, sf_abs]
    r = subprocess.run(cmd, cwd=root, stdout=subprocess.DEVNULL)
    if r.returncode != 0:
        raise RuntimeError(f'Compilation failed (exit {r.returncode})')
    with open(sfc_path, 'rb') as f:
        return f.read()


def main(argv):
    if hasattr(sys.stdout, 'reconfigure'):
        sys.stdout.reconfigure(encoding='utf-8')
        sys.stderr.reconfigure(encoding='utf-8')

    port = os.environ.get('SOFIA_RP2040_PORT')
    sim = False
    flash_path = None
    uf2_path = None
    as_json = False
    autorun = True
    monitor = True
    action = 'run'
    sf_path = None
    hostlist_out = None

    i = 1
    while i < len(argv):
        a = argv[i]
        if a == '--port' and i + 1 < len(argv):
            port = argv[i + 1]; i += 2
        elif a == '--sim':
            sim = True; i += 1
        elif a == '--flash' and i + 1 < len(argv):
            flash_path = argv[i + 1]; i += 2
        elif a == '--uf2' and i + 1 < len(argv):
            uf2_path = argv[i + 1]; i += 2
        elif a == '--json':
            as_json = True; i += 1
        elif a == '--no-autorun':
            autorun = False; i += 1
        elif a == '--no-monitor':
            monitor = False; i += 1
        elif a == '--status':
            action = 'status'; i += 1
        elif a == '--flash-uf2':
            action = 'flash_uf2'; i += 1
        elif a == '--bootsel':
            action = 'bootsel'; i += 1
        elif a == '--info':
            action = 'info'; i += 1
        elif a == '--stop':
            action = 'stop'; i += 1
        elif a == '--erase':
            action = 'erase'; i += 1
        elif a == '--ports':
            action = 'ports'; i += 1
        elif a == '--hostlist' and i + 1 < len(argv):
            action = 'hostlist'; hostlist_out = argv[i + 1]; i += 2
        elif not a.startswith('-') and sf_path is None:
            sf_path = a; i += 1
        else:
            print(__doc__, file=sys.stderr)
            return 2

    if action == 'status':
        st = detect_rp2040_status(preferred_port=port, uf2_path=uf2_path)
        if as_json:
            print(json.dumps(st, ensure_ascii=False))
        else:
            print(st['message'])
        return 0

    if action == 'flash_uf2':
        res = flash_uf2_to_rp2040(uf2_path=uf2_path, preferred_port=port)
        if as_json:
            print(json.dumps(res, ensure_ascii=False))
        else:
            print(res['message'], file=sys.stdout if res['ok'] else sys.stderr)
        return 0 if res['ok'] else 1

    if action == 'ports':
        ports = list_serial_ports()
        if not ports:
            print('(no serial ports detected)')
        else:
            for dev, desc in ports:
                print(f'{dev}\t{desc}')
        return 0

    if action == 'hostlist':
        if not os.path.isfile(DEFAULT_HOSTLIST):
            print(f'rp2040: hostlist.txt missing; run python {os.path.join(HERE, "build.py")}', file=sys.stderr)
            return 1
        shutil.copy2(DEFAULT_HOSTLIST, hostlist_out)
        return 0

    transport = open_transport(port=port, sim=sim, flash_path=flash_path)
    client = Rp2040Client(transport)
    try:
        if action == 'info':
            info = client.hello()
            for k, v in info.items():
                val = f'0x{v:08X}' if k in ('host_api_hash', 'fault_pc', 'fault_lr') else v
                print(f'{k}: {val}')
            return 0

        if action == 'stop':
            client.stop()
            print('[rp2040] Stopped.')
            return 0

        if action == 'erase':
            client.stop()
            client.erase(-1)
            print('[rp2040] Flash slots erased.')
            return 0

        if action == 'bootsel':
            client.bootsel()
            print('[rp2040] Rebooting into BOOTSEL (RPI-RP2) mode...')
            return 0

        if sf_path is None or not os.path.isfile(sf_path):
            print(f'rp2040: file not found: {sf_path}', file=sys.stderr)
            return 2

        # 1. Query board info & live hostlist
        info = client.hello()
        hostlist = client.get_hostlist()
        hl_check = hostlist[:-1] if hostlist.endswith('\n') else hostlist
        hl_hash = zlib.crc32(hl_check.encode('utf-8')) & 0xFFFFFFFF if hl_check else 0
        if hl_hash != info['host_api_hash']:
            raise RuntimeError(f'Hostlist hash mismatch: board=0x{info["host_api_hash"]:08X}, list=0x{hl_hash:08X}')

        # 2. Compile .sf -> .sfc using the board's exact hostlist
        sfc_bytes = compile_sf(sf_path, hostlist)
        sfc_ver, sfc_hash = parse_sfc_header(sfc_bytes)

        # 3. Pre-flight compatibility & size checks before touching Flash
        if sfc_ver != info['sfc_format_ver']:
            raise RuntimeError(f'.sfc format version mismatch: compiled={sfc_ver}, board={info["sfc_format_ver"]}')
        if sfc_hash != info['host_api_hash']:
            raise RuntimeError(f'.sfc host_api_hash mismatch: compiled=0x{sfc_hash:08X}, board=0x{info["host_api_hash"]:08X}')
        if len(sfc_bytes) > info['max_loadable_sfc_bytes']:
            raise RuntimeError(f'.sfc ({len(sfc_bytes)} B) exceeds board max_loadable_sfc_bytes ({info["max_loadable_sfc_bytes"]} B)')
        if len(sfc_bytes) > info['slot_max_bytes']:
            raise RuntimeError(f'.sfc ({len(sfc_bytes)} B) exceeds Flash slot size ({info["slot_max_bytes"]} B)')

        # 4. STOP -> UPLOAD -> COMMIT -> RUN
        client.stop()
        slot_idx = client.upload_sfc(sfc_bytes, sfc_ver=sfc_ver, autorun=autorun)
        slot_name = 'A' if slot_idx == 0 else 'B'
        print(f'[rp2040] Uploaded {len(sfc_bytes)} bytes to Flash Slot {slot_name} (fw {info["fw_version"]})',
              file=sys.stderr, flush=True)
        client.run_slot(slot_idx)
        if not monitor:
            return 0
        return client.monitor_until_idle()
    except Exception as e:
        print(f'rp2040: {e}', file=sys.stderr)
        return 1
    finally:
        transport.close()


if __name__ == '__main__':
    sys.exit(main(sys.argv))
