"""Read debugger-independent state from a Windows minidump."""

from datetime import datetime, timezone
from pathlib import PureWindowsPath
import struct


HEADER = struct.Struct("<6IQ")
DIRECTORY = struct.Struct("<III")
THREAD = struct.Struct("<4I2Q4I")
MEMORY = struct.Struct("<QII")
REGION = struct.Struct("<QQIIQIIII")
MAX_ROWS = 1_000_000
MAX_READ = 60 * 1024

THREAD_LIST, MODULE_LIST, MEMORY_LIST, EXCEPTION, SYSTEM = 3, 4, 5, 6, 7
MEMORY64_LIST, MISC, MEMORY_INFO_LIST = 9, 15, 16
ARCHITECTURES = {0: "x86", 9: "x64", 12: "arm64"}
STREAM_NAMES = {
    THREAD_LIST: "threads", MODULE_LIST: "modules", MEMORY_LIST: "memory",
    EXCEPTION: "exception", SYSTEM: "system", MEMORY64_LIST: "memory64",
    MISC: "misc", MEMORY_INFO_LIST: "virtual_memory",
}


def registers(arch, context):
    if arch == 9:
        flags_offset, required, code = 48, 256, "Q"
        integer = {name: 120 + i * 8 for i, name in enumerate(
            ("rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
             "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"))}
        control = {"rip": 248, "rsp": 152}
    elif arch == 0:
        flags_offset, required, code = 0, 200, "I"
        integer = {name: 156 + i * 4 for i, name in enumerate(("edi", "esi", "ebx", "edx", "ecx", "eax"))}
        control = {"ebp": 180, "eip": 184, "esp": 196}
    elif arch == 12:
        flags_offset, required, code = 0, 272, "Q"
        integer = {f"x{i}": 8 + i * 8 for i in range(29)}
        integer.update(fp=240, lr=248)
        control = {"sp": 256, "pc": 264}
    else:
        return {}
    if len(context) < required:
        return {}
    flags = struct.unpack_from("<I", context, flags_offset)[0]
    offsets = {}
    if flags & 2:
        offsets.update(integer)
    if flags & 1:
        offsets.update(control)
    return {key: hex(struct.unpack_from("<" + code, context, offset)[0])
            for key, offset in offsets.items()}


class Minidump:
    def __init__(self, file):
        self.file = file
        self.size = file.seek(0, 2)
        signature, version, count, directory, _, stamp, self.flags = self.unpack(HEADER, 0)
        if signature != int.from_bytes(b"MDMP", "little") or (version & 0xffff) != 0xa793:
            raise ValueError("The selected file is not a Windows minidump.")
        if not count:
            raise ValueError("The minidump is incomplete: its stream directory is empty.")
        if count > 512 or self.size < directory or count > (self.size - directory) // DIRECTORY.size:
            raise ValueError("The dump stream directory is invalid.")
        self.timestamp = datetime.fromtimestamp(stamp, timezone.utc).isoformat() if stamp else None
        self.streams = {}
        for i in range(count):
            kind, size, rva = self.unpack(DIRECTORY, directory + i * DIRECTORY.size)
            if not kind or not size:
                continue
            self.check_range(rva, size)
            if kind in self.streams and kind in STREAM_NAMES:
                raise ValueError("The dump has duplicate diagnostic streams.")
            self.streams[kind] = (rva, size)

    def check_range(self, rva, size):
        if rva < 0 or size < 0 or rva > self.size or size > self.size - rva:
            raise ValueError("Truncated dump or invalid file offset.")

    def read(self, rva, size):
        self.check_range(rva, size)
        self.file.seek(rva)
        value = self.file.read(size)
        if len(value) != size:
            raise ValueError("Dump changed while being read.")
        return value

    def unpack(self, layout, rva):
        return layout.unpack(self.read(rva, layout.size))

    def records(self, kind, row_size):
        if kind not in self.streams:
            return range(0)
        rva, size = self.streams[kind]
        if size < 4:
            raise ValueError("Short dump record list.")
        count, = self.unpack(struct.Struct("<I"), rva)
        if count > MAX_ROWS or count > (size - 4) // row_size:
            raise ValueError("Invalid dump record count.")
        return range(rva + 4, rva + 4 + count * row_size, row_size)

    def virtual_regions(self):
        if MEMORY_INFO_LIST not in self.streams:
            return []
        rva, size = self.streams[MEMORY_INFO_LIST]
        if size < 16:
            raise ValueError("Short virtual memory list.")
        header, entry, count = self.unpack(struct.Struct("<IIQ"), rva)
        if (header < 16 or header > size or entry < REGION.size or
                count > MAX_ROWS or count > (size - header) // entry):
            raise ValueError("Invalid virtual memory list.")
        result = []
        for i in range(count):
            base, allocation, initial_protect, _, width, state, protect, kind, _ = self.unpack(
                REGION, rva + header + entry * i)
            result.append({"address": hex(base), "size": width, "allocation_base": hex(allocation),
                           "state": {0x1000: "commit", 0x2000: "reserve", 0x10000: "free"}.get(state, hex(state)),
                           "protect": hex(protect), "allocation_protect": hex(initial_protect), "type": hex(kind)})
        return result

    def threads(self):
        return [self.unpack(THREAD, rva) for rva in self.records(THREAD_LIST, THREAD.size)]

    def memory(self):
        ranges = set()

        def add(address, size, rva):
            if size:
                self.check_range(rva, size)
                if size > (1 << 64) - address:
                    raise ValueError("Invalid dump address range.")
                ranges.add((address, size, rva))

        for rva in self.records(MEMORY_LIST, MEMORY.size):
            add(*self.unpack(MEMORY, rva))
        if MEMORY64_LIST in self.streams:
            rva, size = self.streams[MEMORY64_LIST]
            pair = struct.Struct("<QQ")
            if size < 16:
                raise ValueError("Short 64-bit memory list.")
            count, cursor = self.unpack(pair, rva)
            if count > MAX_ROWS or count > (size - 16) // 16:
                raise ValueError("Invalid 64-bit memory list.")
            for i in range(count):
                address, width = self.unpack(pair, rva + 16 + 16 * i)
                add(address, width, cursor)
                cursor += width
        for _, _, _, _, _, start, size, rva, _, _ in self.threads():
            add(start, size, rva)
        return sorted(ranges)

    def read_memory(self, address, size):
        if address < 0 or address >= 1 << 64 or not 0 < size <= MAX_READ:
            raise ValueError("Supply a 64-bit virtual address and a bounded read length.")
        result = bytearray()
        for start, width, rva in self.memory():
            if start <= address < start + width:
                count = min(size - len(result), start + width - address)
                result.extend(self.read(rva + address - start, count))
                address += count
                if len(result) == size:
                    break
            elif start > address:
                break
        return bytes(result)

    def modules(self):
        result = []
        for rva in self.records(MODULE_LIST, 108):
            base, width, checksum, stamp, name_rva = self.unpack(struct.Struct("<QIIII"), rva)
            length, = self.unpack(struct.Struct("<I"), name_rva)
            if length > 8192 or length % 2:
                raise ValueError("Invalid module name in dump.")
            name = PureWindowsPath(self.read(name_rva + 4, length).decode("utf-16-le", errors="replace")).name
            result.append({"name": name, "base": hex(base), "size": width, "timestamp": stamp,
                           "checksum": hex(checksum)})
        return result

    def summary(self, thread_id=None):
        info, info_size = self.streams.get(SYSTEM, (0, 0))
        arch = self.unpack(struct.Struct("<H"), info)[0] if info_size >= 2 else None
        exception = None
        exception_context = None
        modules = self.modules()
        entries = self.threads()
        pid = None
        info, info_size = self.streams.get(MISC, (0, 0))
        if info_size >= 12:
            header, flags, recorded_pid = self.unpack(struct.Struct("<III"), info)
            if header >= 12 and flags & 1:
                pid = recorded_pid
        if EXCEPTION in self.streams:
            rva, size = self.streams[EXCEPTION]
            if size < 168:
                raise ValueError("Short exception stream.")
            crash_thread, _, code, flags, _, address, count, _ = self.unpack(struct.Struct("<4I2Q2I"), rva)
            if count > 15:
                raise ValueError("Invalid exception parameter count.")
            params = self.unpack(struct.Struct(f"<{count}Q"), rva + 40)
            exception = {"thread_id": crash_thread, "code": hex(code), "flags": hex(flags),
                         "address": hex(address), "parameters": [hex(v) for v in params]}
            if code in (0xc0000005, 0xc0000006) and count >= 2:
                exception.update(access={0: "read", 1: "write", 8: "execute"}.get(params[0], str(params[0])),
                                 access_address=hex(params[1]))
            for module in modules:
                base = int(module["base"], 16)
                if base <= address < base + module["size"]:
                    exception["location"] = module["name"] + "+" + hex(address - base)
                    break
            if thread_id in (None, crash_thread):
                exception_context = self.unpack(struct.Struct("<II"), rva + 160)
                thread_id = crash_thread
        if thread_id is None and entries:
            thread_id = entries[0][0]
        thread = next((entry for entry in entries if entry[0] == thread_id), None)
        context = exception_context if exception_context and exception_context[0] else (thread[-2:] if thread else None)
        if thread_id is not None and not thread and not context:
            raise ValueError("The requested thread is not in the dump.")
        if context and context[0] > 64 * 1024:
            raise ValueError("Invalid thread context size.")
        return {"architecture": ARCHITECTURES.get(arch, "unknown"), "timestamp_utc": self.timestamp,
                "pid": pid, "flags": hex(self.flags), "exception": exception,
                "thread_id": thread_id, "thread_ids": [entry[0] for entry in entries],
                "registers": registers(arch, self.read(context[1], context[0])) if context else {},
                "stack": {"address": hex(thread[5]), "captured_bytes": thread[6]} if thread else None,
                "modules": modules, "streams": [STREAM_NAMES.get(kind, str(kind)) for kind in self.streams]}
