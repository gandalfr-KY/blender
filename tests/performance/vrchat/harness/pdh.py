"""Windows GPU Process Memory performance counters."""

import os
import re


INSTANCE = re.compile(r"pid_(\d+)_(luid_0x[0-9a-f]+_0x[0-9a-f]+_phys_\d+)(?:#\d+)?", re.I)
MIB = 1024 ** 2


def process_memory_mb(items, pid):
    """Sum valid WDDM instances for the exact PID across adapter LUIDs."""
    values = []
    for name, status, value in items:
        match = INSTANCE.fullmatch(name)
        if match and int(match[1]) == pid:
            if status not in (0, 1) or value < 0:
                return None
            values.append(value)
    return sum(values) / MIB if values else None


if os.name == "nt":
    import ctypes
    from ctypes import wintypes

    class CounterValue(ctypes.Structure):
        _fields_ = [("status", wintypes.DWORD), ("large", ctypes.c_longlong)]

    class CounterItem(ctypes.Structure):
        _fields_ = [("name", wintypes.LPWSTR), ("value", CounterValue)]

    def load_pdh():
        pdh = ctypes.WinDLL("pdh.dll")
        handle = wintypes.HANDLE
        dword_ptr = ctypes.POINTER(wintypes.DWORD)
        signatures = {
            "PdhOpenQueryW": [wintypes.LPCWSTR, ctypes.c_size_t, ctypes.POINTER(handle)],
            "PdhAddEnglishCounterW": [handle, wintypes.LPCWSTR, ctypes.c_size_t, ctypes.POINTER(handle)],
            "PdhCollectQueryData": [handle],
            "PdhGetFormattedCounterArrayW": [handle, wintypes.DWORD, dword_ptr, dword_ptr, ctypes.c_void_p],
            "PdhCloseQuery": [handle],
        }
        for name, args in signatures.items():
            function = getattr(pdh, name)
            function.argtypes = args
            function.restype = wintypes.DWORD
        return pdh


class WddmMemory:
    def __enter__(self):
        self.counters = {}
        self.query = None
        if os.name != "nt":
            return self
        try:
            self.pdh = load_pdh()
        except (OSError, AttributeError):
            return self
        query = wintypes.HANDLE()
        if self.pdh.PdhOpenQueryW(None, 0, ctypes.byref(query)) == 0:
            self.query = query
            for field in ("Dedicated", "Shared"):
                counter = wintypes.HANDLE()
                path = rf"\GPU Process Memory(*)\{field} Usage"
                if self.pdh.PdhAddEnglishCounterW(query, path, 0, ctypes.byref(counter)) == 0:
                    self.counters[field.lower()] = counter
        return self

    def __exit__(self, *exc):
        if self.query:
            self.pdh.PdhCloseQuery(self.query)

    def _items(self, counter):
        query = self.pdh.PdhGetFormattedCounterArrayW
        more_data = 0x800007D2
        fmt_large_noscale = 0x400 | 0x1000
        for _ in range(3):
            size, count = wintypes.DWORD(), wintypes.DWORD()
            if query(counter, fmt_large_noscale, ctypes.byref(size), ctypes.byref(count), None) != more_data:
                break
            buffer = ctypes.create_string_buffer(size.value)
            status = query(counter, fmt_large_noscale, ctypes.byref(size), ctypes.byref(count), buffer)
            if status == 0:
                items = ctypes.cast(buffer, ctypes.POINTER(CounterItem))
                return [(item.name, item.value.status, item.value.large)
                        for item in items[:count.value] if item.name]
            if status != more_data:
                break
        return []

    def sample(self, pid):
        if not self.counters or self.pdh.PdhCollectQueryData(self.query):
            return {}
        return {
            field + "_mb": process_memory_mb(self._items(counter), pid)
            for field, counter in self.counters.items()
        }
