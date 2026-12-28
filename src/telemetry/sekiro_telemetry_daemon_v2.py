import argparse
import ctypes
from ctypes import wintypes as wt
import csv
import json
import os
import pathlib
import shutil
import statistics
import subprocess
import sys
import time
import uuid

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import telemetry_v2_logic as t2

GAME_DIR = pathlib.Path(__file__).resolve().parent
LOG_DIR = GAME_DIR / 'telemetry_logs'
SNAP_DIR = LOG_DIR / 'snapshots'
REPORT_DIR = LOG_DIR / 'reports'
PID_FILE = LOG_DIR / 'daemon.pid'
STOP_FILE = LOG_DIR / 'daemon.stop'
LATEST_PTR = LOG_DIR / 'latest_session.txt'
ACTIVE_DAEMON_FILE = LOG_DIR / 'active_daemon.json'

SEKIRO_PLAN = '71e6e0a4-c377-4f3c-9b5d-46cc4ee83e61'
BALANCED_PLAN = '381b4222-f694-41f0-9685-ff5bb260df2e'

# Pin telemetry to BELOW_NORMAL priority and logical CPU 11 (last E-core) so P-cores stay 100% free for Sekiro
k32 = ctypes.WinDLL('kernel32', use_last_error=True)
k32.GetCurrentProcess.argtypes = []
k32.GetCurrentProcess.restype = wt.HANDLE
k32.SetPriorityClass.argtypes = [wt.HANDLE, wt.DWORD]
k32.SetPriorityClass.restype = wt.BOOL
k32.SetProcessAffinityMask.argtypes = [wt.HANDLE, ctypes.c_size_t]
k32.SetProcessAffinityMask.restype = wt.BOOL
k32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
k32.OpenProcess.restype = wt.HANDLE
k32.CloseHandle.argtypes = [wt.HANDLE]
k32.CloseHandle.restype = wt.BOOL

def can_terminate_pid(pid):
    """Return (can_kill: bool, winerror: int) by testing OpenProcess(PROCESS_TERMINATE)."""
    if not pid or pid <= 0:
        return (False, 0)
    h = k32.OpenProcess(0x0001, False, int(pid))  # PROCESS_TERMINATE
    if h:
        k32.CloseHandle(h)
        return (True, 0)
    return (False, int(ctypes.get_last_error()))

_PIN_STATUS = {'prio_ok': False, 'prio_err': 0, 'aff_ok': False, 'aff_err': 0, 'aff_mask': 0}
try:
    _hproc = k32.GetCurrentProcess()
    _PIN_STATUS['prio_ok'] = bool(k32.SetPriorityClass(_hproc, 0x00004000))  # BELOW_NORMAL_PRIORITY_CLASS
    if not _PIN_STATUS['prio_ok']:
        _PIN_STATUS['prio_err'] = ctypes.get_last_error()
    cnt = os.cpu_count() or 1
    if cnt >= 8:
        _mask = 1 << (cnt - 1)
        _PIN_STATUS['aff_mask'] = _mask
        _PIN_STATUS['aff_ok'] = bool(k32.SetProcessAffinityMask(_hproc, ctypes.c_size_t(_mask)))
        if not _PIN_STATUS['aff_ok']:
            _PIN_STATUS['aff_err'] = ctypes.get_last_error()
except Exception as _e:
    _PIN_STATUS['exc'] = str(_e)

import psutil

# --- Single-instance Win32 Named Mutex ---
ERROR_ALREADY_EXISTS = 183
_mutex_handle = None

def acquire_singleton_mutex():
    global _mutex_handle
    try:
        k = ctypes.WinDLL('kernel32', use_last_error=True)
        h = k.CreateMutexW(None, True, 'Local\\SekiroTelemetryDaemonMutex_v2')
        if not h:
            return True
        if ctypes.get_last_error() == ERROR_ALREADY_EXISTS:
            k.CloseHandle(h)
            return False
        _mutex_handle = h
        return True
    except Exception:
        return True

def release_singleton_mutex():
    global _mutex_handle
    if _mutex_handle:
        try:
            ctypes.windll.kernel32.ReleaseMutex(_mutex_handle)
            ctypes.windll.kernel32.CloseHandle(_mutex_handle)
        except Exception:
            pass
        _mutex_handle = None

# --- NVML (NVIDIA GeForce MX550 in-process metrics) ---
nvml = None
nvml_dev = None
class NVML_UTIL(ctypes.Structure):
    _fields_ = [('gpu', ctypes.c_uint), ('memory', ctypes.c_uint)]
class NVML_MEM(ctypes.Structure):
    _fields_ = [('total', ctypes.c_ulonglong), ('free', ctypes.c_ulonglong), ('used', ctypes.c_ulonglong)]

try:
    nvml = ctypes.WinDLL(r'C:\Windows\System32\nvml.dll')
    if nvml.nvmlInit_v2() == 0:
        dev = ctypes.c_void_p()
        if nvml.nvmlDeviceGetHandleByIndex_v2(0, ctypes.byref(dev)) == 0:
            nvml_dev = dev
except Exception:
    nvml = None

THROT_BITS = [
    (0x0001, 'GpuIdle'),
    (0x0002, 'AppClocks'),
    (0x0004, 'SwPowerCap'),
    (0x0008, 'HwSlowdown'),
    (0x0010, 'SyncBoost'),
    (0x0020, 'SwThermal'),
    (0x0040, 'HwThermal'),
    (0x0080, 'HwPowerBrake'),
    (0x0100, 'DispClock'),
]

def decode_throt(mask):
    if mask == 0:
        return 'none'
    names = [name for bit, name in THROT_BITS if mask & bit]
    return '|'.join(names) if names else hex(mask)

def read_nvml():
    if not nvml or not nvml_dev:
        return (-1, -1, -1, -1.0, -1, -1, -1, -1, 'no_nvml')
    u = NVML_UTIL()
    m = NVML_MEM()
    pwr = ctypes.c_uint(0)
    temp = ctypes.c_uint(0)
    clk = ctypes.c_uint(0)
    mclk = ctypes.c_uint(0)
    pst = ctypes.c_uint(99)
    throt = ctypes.c_ulonglong(0)
    gpu_u = u.gpu if nvml.nvmlDeviceGetUtilizationRates(nvml_dev, ctypes.byref(u)) == 0 else -1
    mem_u = u.memory if gpu_u != -1 else -1
    vram_mb = (m.used // 1048576) if nvml.nvmlDeviceGetMemoryInfo(nvml_dev, ctypes.byref(m)) == 0 else -1
    pwr_w = round(pwr.value / 1000.0, 2) if nvml.nvmlDeviceGetPowerUsage(nvml_dev, ctypes.byref(pwr)) == 0 else -1.0
    temp_c = temp.value if nvml.nvmlDeviceGetTemperature(nvml_dev, 0, ctypes.byref(temp)) == 0 else -1
    clk_mhz = clk.value if nvml.nvmlDeviceGetClockInfo(nvml_dev, 0, ctypes.byref(clk)) == 0 else -1
    mclk_mhz = mclk.value if nvml.nvmlDeviceGetClockInfo(nvml_dev, 2, ctypes.byref(mclk)) == 0 else -1
    pstate = pst.value if nvml.nvmlDeviceGetPerformanceState(nvml_dev, ctypes.byref(pst)) == 0 else -1
    th = throt.value if nvml.nvmlDeviceGetCurrentClocksThrottleReasons(nvml_dev, ctypes.byref(throt)) == 0 else 0
    return (gpu_u, mem_u, vram_mb, pwr_w, temp_c, clk_mhz, mclk_mhz, pstate, decode_throt(th))

# --- Powrprof Active Power Scheme & CPU Nominal Base Clock ---
powrprof = ctypes.WinDLL('powrprof.dll')
class GUID(ctypes.Structure):
    _fields_ = [('Data1', ctypes.c_uint32), ('Data2', ctypes.c_uint16), ('Data3', ctypes.c_uint16), ('Data4', ctypes.c_ubyte * 8)]
powrprof.PowerGetActiveScheme.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.POINTER(GUID))]
powrprof.PowerGetActiveScheme.restype = ctypes.c_uint32

class PROCESSOR_POWER_INFORMATION(ctypes.Structure):
    _fields_ = [
        ('Number', wt.ULONG), ('MaxMhz', wt.ULONG), ('CurrentMhz', wt.ULONG),
        ('MhzLimit', wt.ULONG), ('MaxIdleState', wt.ULONG), ('CurrentIdleState', wt.ULONG),
    ]

def get_base_mhz():
    try:
        cnt = os.cpu_count() or 12
        arr = (PROCESSOR_POWER_INFORMATION * cnt)()
        if powrprof.CallNtPowerInformation(11, None, 0, arr, ctypes.sizeof(arr)) == 0:
            return float(arr[0].MaxMhz or 1700)
    except Exception:
        pass
    return 1700.0

BASE_MHZ = get_base_mhz()

class PERFORMANCE_INFORMATION(ctypes.Structure):
    _fields_ = [
        ('cb', wt.DWORD),
        ('CommitTotal', ctypes.c_size_t),
        ('CommitLimit', ctypes.c_size_t),
        ('CommitPeak', ctypes.c_size_t),
        ('PhysicalTotal', ctypes.c_size_t),
        ('PhysicalAvailable', ctypes.c_size_t),
        ('SystemCache', ctypes.c_size_t),
        ('KernelTotal', ctypes.c_size_t),
        ('KernelPaged', ctypes.c_size_t),
        ('KernelNonpaged', ctypes.c_size_t),
        ('PageSize', ctypes.c_size_t),
        ('HandleCount', wt.DWORD),
        ('ProcessCount', wt.DWORD),
        ('ThreadCount', wt.DWORD),
    ]

try:
    k32.K32GetPerformanceInfo.argtypes = [ctypes.POINTER(PERFORMANCE_INFORMATION), wt.DWORD]
    k32.K32GetPerformanceInfo.restype = wt.BOOL
except Exception:
    pass

def get_commit_info():
    """Return (commit_used_mb, commit_limit_mb, np_pool_mb) with zero subprocess overhead."""
    try:
        pi = PERFORMANCE_INFORMATION()
        pi.cb = ctypes.sizeof(pi)
        if k32.K32GetPerformanceInfo(ctypes.byref(pi), pi.cb):
            pm = pi.PageSize / 1048576.0
            return (round(pi.CommitTotal * pm, 1), round(pi.CommitLimit * pm, 1), round(pi.KernelNonpaged * pm, 1))
    except Exception:
        pass
    return (-1.0, -1.0, -1.0)

def get_power_scheme():
    try:
        pg = ctypes.POINTER(GUID)()
        if powrprof.PowerGetActiveScheme(None, ctypes.byref(pg)) == 0 and pg:
            g = str(uuid.UUID(bytes_le=bytes(pg.contents))).lower()
            ctypes.windll.kernel32.LocalFree(pg)
            if g == SEKIRO_PLAN:
                return 'Sekiro60FPS'
            if g == BALANCED_PLAN:
                return 'Balanced'
            return g
    except Exception:
        pass
    return 'unknown'

# --- Dynamic DXGI Adapter LUID Discovery & Deep In-Process PDH Monitor ---
class PDH_FMT_COUNTERVALUE(ctypes.Structure):
    _fields_ = [('CStatus', wt.DWORD), ('pad', wt.DWORD), ('doubleValue', ctypes.c_double)]

class PDH_FMT_COUNTERVALUE_ITEM_W(ctypes.Structure):
    _fields_ = [('szName', wt.LPWSTR), ('FmtValue', PDH_FMT_COUNTERVALUE)]

class _DXGI_LUID(ctypes.Structure):
    _fields_ = [('LowPart', wt.DWORD), ('HighPart', wt.LONG)]

class _DXGI_ADAPTER_DESC1(ctypes.Structure):
    _fields_ = [
        ('Description', wt.WCHAR * 128), ('VendorId', wt.UINT), ('DeviceId', wt.UINT),
        ('SubSysId', wt.UINT), ('Revision', wt.UINT),
        ('DedicatedVideoMemory', ctypes.c_size_t), ('DedicatedSystemMemory', ctypes.c_size_t),
        ('SharedSystemMemory', ctypes.c_size_t), ('AdapterLuid', _DXGI_LUID), ('Flags', wt.UINT)
    ]

def discover_gpu_luids():
    """Return {'intel': 'luid_0x..._phys_0', 'nvidia': 'luid_0x..._phys_0'} via DXGI EnumAdapters1."""
    luids = {'intel': None, 'nvidia': None}
    try:
        dxgi = ctypes.WinDLL('dxgi.dll')
        iid = GUID(0x770aae78, 0xf26f, 0x4dba, (ctypes.c_ubyte * 8)(0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87))
        fac = ctypes.c_void_p()
        if dxgi.CreateDXGIFactory1(ctypes.byref(iid), ctypes.byref(fac)) != 0 or not fac:
            return luids
        vt = ctypes.cast(ctypes.cast(fac, ctypes.POINTER(ctypes.c_void_p))[0], ctypes.POINTER(ctypes.c_void_p))
        EnumAdapters1 = ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, wt.UINT, ctypes.POINTER(ctypes.c_void_p))(vt[12])
        ReleaseF = ctypes.WINFUNCTYPE(wt.ULONG, ctypes.c_void_p)(vt[2])
        for i in range(8):
            ad = ctypes.c_void_p()
            if EnumAdapters1(fac, i, ctypes.byref(ad)) != 0 or not ad:
                break
            avt = ctypes.cast(ctypes.cast(ad, ctypes.POINTER(ctypes.c_void_p))[0], ctypes.POINTER(ctypes.c_void_p))
            GetDesc1 = ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, ctypes.POINTER(_DXGI_ADAPTER_DESC1))(avt[10])
            ReleaseA = ctypes.WINFUNCTYPE(wt.ULONG, ctypes.c_void_p)(avt[2])
            d = _DXGI_ADAPTER_DESC1()
            if GetDesc1(ad, ctypes.byref(d)) == 0:
                ls = f'luid_0x{(d.AdapterLuid.HighPart & 0xFFFFFFFF):08X}_0x{(d.AdapterLuid.LowPart & 0xFFFFFFFF):08X}_phys_0'
                if d.VendorId == 0x8086 and not luids['intel']:
                    luids['intel'] = ls
                elif d.VendorId == 0x10DE and not luids['nvidia']:
                    luids['nvidia'] = ls
            ReleaseA(ad)
        ReleaseF(fac)
    except Exception:
        pass
    return luids

class DeepPdhMonitor:
    def __init__(self, pcore_ids=(0, 2), ecore_ids=(4, 5, 6, 7)):
        self.pdh = None
        self.query = ctypes.c_void_p()
        self.p_handles = []
        self.e_handles = []
        self.scalars = {}
        self.iris_eng_handle = None
        self.luids = discover_gpu_luids()
        self._dwm_pid = 0
        self._pid_names = {}
        self._arr_buf = (ctypes.c_byte * 16384)()
        try:
            self.pdh = ctypes.WinDLL('pdh.dll')
            self.pdh.PdhOpenQueryW.argtypes = [wt.LPCWSTR, ctypes.c_size_t, ctypes.POINTER(ctypes.c_void_p)]
            self.pdh.PdhOpenQueryW.restype = ctypes.c_uint32
            self.pdh.PdhAddEnglishCounterW.argtypes = [ctypes.c_void_p, wt.LPCWSTR, ctypes.c_size_t, ctypes.POINTER(ctypes.c_void_p)]
            self.pdh.PdhAddEnglishCounterW.restype = ctypes.c_uint32
            self.pdh.PdhCollectQueryData.argtypes = [ctypes.c_void_p]
            self.pdh.PdhCollectQueryData.restype = ctypes.c_uint32
            self.pdh.PdhGetFormattedCounterValue.argtypes = [ctypes.c_void_p, wt.DWORD, ctypes.POINTER(wt.DWORD), ctypes.POINTER(PDH_FMT_COUNTERVALUE)]
            self.pdh.PdhGetFormattedCounterValue.restype = ctypes.c_uint32
            self.pdh.PdhGetFormattedCounterArrayW.argtypes = [ctypes.c_void_p, wt.DWORD, ctypes.POINTER(wt.DWORD), ctypes.POINTER(wt.DWORD), ctypes.c_void_p]
            self.pdh.PdhGetFormattedCounterArrayW.restype = ctypes.c_uint32
            self.pdh.PdhCloseQuery.argtypes = [ctypes.c_void_p]

            if self.pdh.PdhOpenQueryW(None, 0, ctypes.byref(self.query)) != 0:
                self.query = None
                return

            def add_counter(path):
                h = ctypes.c_void_p()
                if self.pdh.PdhAddEnglishCounterW(self.query, path, 0, ctypes.byref(h)) == 0:
                    return h
                return None

            for cid in pcore_ids:
                h = add_counter(f'\\Processor Information(0,{cid})\\% Processor Performance')
                if h:
                    self.p_handles.append(h)
            for cid in ecore_ids:
                h = add_counter(f'\\Processor Information(0,{cid})\\% Processor Performance')
                if h:
                    self.e_handles.append(h)

            scalar_paths = {
                'disk_read_lat_s': r'\PhysicalDisk(_Total)\Avg. Disk sec/Read',
                'disk_read_bps': r'\PhysicalDisk(_Total)\Disk Read Bytes/sec',
                'disk_busy_pct': r'\PhysicalDisk(_Total)\% Disk Time',
                'hard_pf_s': r'\Memory\Pages Input/sec',
                'ctx_sw_s': r'\System\Context Switches/sec',
            }
            if self.luids['intel']:
                il = self.luids['intel']
                scalar_paths['iris_shared_b'] = f'\\GPU Adapter Memory({il})\\Shared Usage'
                self.iris_eng_handle = add_counter(f'\\GPU Engine(*{il}*)\\Utilization Percentage')
            if self.luids['nvidia']:
                nl = self.luids['nvidia']
                scalar_paths['mx550_shared_b'] = f'\\GPU Adapter Memory({nl})\\Shared Usage'

            for k, path in scalar_paths.items():
                h = add_counter(path)
                if h:
                    self.scalars[k] = h

            self.pdh.PdhCollectQueryData(self.query)
        except Exception:
            self.query = None

    def _get_dwm_pid(self):
        if self._dwm_pid and psutil.pid_exists(self._dwm_pid):
            return self._dwm_pid
        for pr in psutil.process_iter(['pid', 'name']):
            try:
                if pr.info['name'] and pr.info['name'].lower() == 'dwm.exe':
                    self._dwm_pid = pr.info['pid']
                    return self._dwm_pid
            except Exception:
                continue
        return 0

    def _get_proc_name(self, pid):
        if pid in self._pid_names:
            return self._pid_names[pid]
        if len(self._pid_names) > 256:
            self._pid_names.clear()
        try:
            nm = psutil.Process(pid).name()
        except Exception:
            nm = f'pid_{pid}'
        self._pid_names[pid] = nm
        return nm

    def _read_scalar(self, key, default=0.0):
        h = self.scalars.get(key)
        if not h:
            return default
        v = PDH_FMT_COUNTERVALUE()
        if self.pdh.PdhGetFormattedCounterValue(h, 0x200, None, ctypes.byref(v)) == 0 and v.CStatus == 0:
            return v.doubleValue
        return default

    def _read_iris_engines(self, sekiro_pid):
        if not self.iris_eng_handle:
            return (0.0, 0.0, 0.0, '')
        bs = wt.DWORD(len(self._arr_buf))
        ic = wt.DWORD(0)
        rc = self.pdh.PdhGetFormattedCounterArrayW(self.iris_eng_handle, 0x200, ctypes.byref(bs), ctypes.byref(ic), self._arr_buf)
        if rc == 0x800007D2:  # PDH_MORE_DATA
            new_sz = max(bs.value + 4096, len(self._arr_buf) * 2)
            self._arr_buf = (ctypes.c_byte * new_sz)()
            bs = wt.DWORD(new_sz)
            rc = self.pdh.PdhGetFormattedCounterArrayW(self.iris_eng_handle, 0x200, ctypes.byref(bs), ctypes.byref(ic), self._arr_buf)
        if rc != 0 or ic.value == 0:
            return (0.0, 0.0, 0.0, '')

        arr = ctypes.cast(self._arr_buf, ctypes.POINTER(PDH_FMT_COUNTERVALUE_ITEM_W))
        eng_totals = {}
        pid_eng_totals = {}
        dwm_pid = self._get_dwm_pid()
        for i in range(ic.value):
            it = arr[i]
            if it.FmtValue.CStatus != 0:
                continue
            val = it.FmtValue.doubleValue
            if val <= 0.05:
                continue
            name = it.szName or ''
            # Expected: pid_1234_luid_0x00000000_0x00016D5D_phys_0_eng_0_engtype_3D
            if not name.startswith('pid_'):
                continue
            p_end = name.find('_', 4)
            if p_end < 0:
                continue
            try:
                pid = int(name[4:p_end])
            except ValueError:
                continue
            eng_idx = name.find('_eng_', p_end)
            eng_key = name[eng_idx:] if eng_idx >= 0 else '_eng_0'
            eng_totals[eng_key] = eng_totals.get(eng_key, 0.0) + val
            pe = pid_eng_totals.setdefault(pid, {})
            pe[eng_key] = pe.get(eng_key, 0.0) + val

        iris_pct = min(100.0, max(eng_totals.values())) if eng_totals else 0.0
        dwm_pct = min(100.0, max(pid_eng_totals.get(dwm_pid, {}).values())) if dwm_pid in pid_eng_totals else 0.0
        sek_pct = min(100.0, max(pid_eng_totals.get(sekiro_pid, {}).values())) if (sekiro_pid > 0 and sekiro_pid in pid_eng_totals) else 0.0
        top_proc = ''
        best_p = 0.0
        best_pid = 0
        for pid, pe in pid_eng_totals.items():
            if sekiro_pid > 0 and pid == sekiro_pid:
                continue
            pv = min(100.0, max(pe.values()))
            if pv > best_p:
                best_p = pv
                best_pid = pid
        if best_pid > 0 and best_p >= 5.0:
            top_proc = f'{self._get_proc_name(best_pid)}:{best_p:.1f}%'
        return (round(iris_pct, 1), round(dwm_pct, 1), round(sek_pct, 1), top_proc)

    def sample(self, sekiro_pid=0):
        empty = (-1.0, -1, -1.0, -1, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, '')
        if not self.pdh or not self.query:
            return empty
        try:
            if self.pdh.PdhCollectQueryData(self.query) != 0:
                return empty
            def read_grp(handles):
                vals = []
                v = PDH_FMT_COUNTERVALUE()
                for h in handles:
                    if self.pdh.PdhGetFormattedCounterValue(h, 0x200, None, ctypes.byref(v)) == 0 and v.CStatus == 0:
                        if v.doubleValue > 0.1:
                            vals.append(v.doubleValue)
                return (sum(vals) / len(vals)) if vals else 0.0
            pp = read_grp(self.p_handles)
            ep = read_grp(self.e_handles)
            pmhz = int(round(BASE_MHZ * pp / 100.0)) if pp > 0 else 0
            emhz = int(round(BASE_MHZ * ep / 100.0)) if ep > 0 else 0
            disk_lat = round(self._read_scalar('disk_read_lat_s') * 1000.0, 2)
            disk_mbs = round(self._read_scalar('disk_read_bps') / 1048576.0, 2)
            disk_busy = round(self._read_scalar('disk_busy_pct'), 1)
            hard_pf = round(self._read_scalar('hard_pf_s'), 1)
            ctx_sw = round(self._read_scalar('ctx_sw_s'), 0)
            iris_shared = round(self._read_scalar('iris_shared_b') / 1048576.0, 1)
            mx550_shared = round(self._read_scalar('mx550_shared_b') / 1048576.0, 1)
            iris_pct, dwm_pct, sek_iris_pct, top_iris = self._read_iris_engines(sekiro_pid)
            return (
                round(pp, 1), pmhz, round(ep, 1), emhz,
                disk_mbs, disk_lat, disk_busy, hard_pf, ctx_sw,
                iris_pct, dwm_pct, sek_iris_pct, iris_shared, mx550_shared, top_iris
            )
        except Exception:
            return empty

    def close(self):
        if self.pdh and self.query:
            try:
                self.pdh.PdhCloseQuery(self.query)
            except Exception:
                pass
            self.query = None

# --- Log / Telemetry Helpers ---
def log_event(log_path, msg):
    ts = time.strftime('%Y-%m-%d %H:%M:%S')
    with open(log_path, 'a', encoding='utf-8') as f:
        f.write(f'[{ts}] {msg}\n')

def tail_modengine_log(state, log_path):
    p = GAME_DIR / 'modengine_load.log'
    if not p.exists():
        return
    try:
        sz = p.stat().st_size
        if sz < state['log_pos']:
            state['log_pos'] = 0
            state['sanitized'] = 0
            state['veh'] = 0
            log_event(log_path, 'modengine_load.log rotated/reset (new game launch)')
        if sz > state['log_pos']:
            with open(p, 'r', encoding='utf-8', errors='replace') as f:
                f.seek(state['log_pos'])
                chunk = f.read()
                state['log_pos'] = f.tell()
            for ln in chunk.splitlines():
                if any(k in ln for k in ('[CrashFix]', '[CRASH', '[Upscaler]', '0xc000', 'FATAL', 'Shutting down', 'Present', 'Hooked', 'Active SwapChain', 'SetMaximumFrameLatency', 'WaitableTimer')):
                    log_event(log_path, f'ME: {ln}')
                if '[CrashFix] Sanitized' in ln:
                    state['sanitized'] += 1
                if '[CrashFix] VEH' in ln:
                    state['veh'] += 1
    except Exception as e:
        log_event(log_path, f'log tail err: {e}')

def snapshot_session_files(log_path):
    SNAP_DIR.mkdir(parents=True, exist_ok=True)
    stamp = time.strftime('%Y%m%d_%H%M%S')
    saved = {}
    targets = (
        (GAME_DIR / 'sekiro_perf.csv', 'sekiro_perf'),
        (GAME_DIR / 'sekiro_hitches.csv', 'sekiro_hitches'),
        (GAME_DIR / 'modengine_load.log', 'modengine_load'),
        (LOG_DIR / 'last_crash_forensics.log', 'crash_forensics'),
    )
    for src, dst_prefix in targets:
        if src.exists():
            ext = src.suffix
            dst = SNAP_DIR / f'{dst_prefix}_{stamp}{ext}'
            try:
                shutil.copy2(src, dst)
                saved[dst_prefix] = dst
                log_event(log_path, f'Snapshot saved -> snapshots/{dst.name}')
            except Exception as e:
                log_event(log_path, f'Snapshot {src.name} failed: {e}')
    return saved

def check_win_crashes(log_path, since_ts=None):
    try:
        si = subprocess.STARTUPINFO()
        si.dwFlags |= subprocess.STARTF_USESHOWWINDOW
        si.wShowWindow = 0
        t_expr = f"[datetime]::Parse('{since_ts}')" if since_ts else "(Get-Date).AddMinutes(-30)"
        cmd = [
            'powershell', '-NoProfile', '-WindowStyle', 'Hidden', '-Command',
            f"$c={t_expr}; Get-WinEvent -FilterHashtable @{{LogName='Application';Id=1000;StartTime=$c}} -ErrorAction SilentlyContinue | Where-Object {{$_.Message -match 'sekiro'}} | Select-Object -First 3 | Format-List TimeCreated,Message"
        ]
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=10, startupinfo=si, creationflags=0x08000000)
        if res.stdout.strip():
            log_event(log_path, 'Windows EventLog Crash Found:\n' + res.stdout.strip())
        else:
            log_event(log_path, 'Windows EventLog check after sekiro exit: 0 crashes')
    except Exception as e:
        log_event(log_path, f'EventLog check err: {e}')

UPSCALE_MODE_NAMES = {'0': 'Fast1Pass', '1': 'FSR1_HQ_2Pass', '2': 'Off_Bilinear'}

def read_latest_perf():
    """Return ((7 legacy perf cols), (work_ms, upscale_ms, pace_wait_ms, present_ms, upscale_mode))."""
    empty7 = ('', '', '', '', '', '', '')
    empty5 = ('', '', '', '', '')
    p = GAME_DIR / 'sekiro_perf.csv'
    if not p.exists():
        return (empty7, empty5)
    try:
        with open(p, 'rb') as f:
            f.seek(0, os.SEEK_END)
            end = f.tell()
            f.seek(max(0, end - 1024))
            lines = f.read().decode('utf-8', errors='replace').splitlines()
        for ln in reversed(lines):
            ln = ln.strip()
            if ln and not ln.startswith('elapsed_s'):
                parts = ln.split(',')
                if len(parts) == 14:
                    mode = UPSCALE_MODE_NAMES.get(parts[13], parts[13])
                    return (tuple(parts[:7]), (parts[7], parts[8], parts[9], parts[10], mode))
                if len(parts) == 7:
                    return (tuple(parts), empty5)
    except Exception:
        pass
    return (empty7, empty5)

def find_sekiro(cached_proc):
    if cached_proc is not None:
        try:
            if cached_proc.is_running() and cached_proc.name().lower() == 'sekiro.exe':
                return cached_proc
        except Exception:
            pass
    for pr in psutil.process_iter(['pid', 'name']):
        try:
            if pr.info['name'] and pr.info['name'].lower() == 'sekiro.exe':
                pr.cpu_percent(None)
                return pr
        except Exception:
            continue
    return None

def top_bg_consumers(prev_times):
    # Delta CPU seconds since last dip check (zero overhead during smooth play)
    cur_times = {}
    deltas = []
    for pr in psutil.process_iter(['pid', 'name', 'cpu_times']):
        try:
            pid = pr.info['pid']
            nm = pr.info['name'] or ''
            low = nm.lower()
            if not low or low in ('system idle process', 'system', 'sekiro.exe', 'idle'):
                continue
            ct = pr.info['cpu_times']
            if ct:
                tot = ct.user + ct.system
                cur_times[pid] = tot
                if pid in prev_times:
                    d = tot - prev_times[pid]
                    if d > 0.05:
                        deltas.append((round(d, 2), nm))
        except Exception:
            continue
    prev_times.clear()
    prev_times.update(cur_times)
    return sorted(deltas, reverse=True)[:3]

def top_mem_consumers(limit=5):
    """Return top processes by private commit MB when system commit nears exhaustion."""
    items = []
    for pr in psutil.process_iter(['name', 'memory_info']):
        try:
            mi = pr.info['memory_info']
            priv = getattr(mi, 'private', getattr(mi, 'vms', 0))
            items.append((round(priv / 1048576.0, 1), pr.info['name'] or '?'))
        except Exception:
            continue
    return sorted(items, reverse=True)[:limit]

def _f(row, key, default=None):
    v = row.get(key, '')
    if v in ('', None):
        return default
    try:
        return float(v)
    except Exception:
        return default

def _pct(vals, p):
    if not vals:
        return None
    s = sorted(vals)
    idx = min(len(s) - 1, max(0, int(round((p / 100.0) * (len(s) - 1)))))
    return s[idx]

def collect_bg_cpu_totals():
    totals = {}
    for pr in psutil.process_iter(['pid', 'name', 'cpu_times']):
        try:
            pid = pr.info['pid']
            nm = pr.info['name'] or ''
            low = nm.lower()
            if not low or low in ('system idle process', 'system', 'idle'):
                continue
            ct = pr.info['cpu_times']
            if ct:
                totals[pid] = (nm, ct.user + ct.system)
        except Exception:
            continue
    return totals

def generate_session_report(csv_path, log_path=None, hitch_path=None, forensics_path=None, profile='gameplay', expected_launch_id=None, session_start_epoch_s=None):
    csv_path = pathlib.Path(csv_path)
    if not csv_path.exists():
        return None
    REPORT_DIR.mkdir(parents=True, exist_ok=True)
    with open(csv_path, 'r', encoding='utf-8', errors='replace') as fh:
        all_rows = list(csv.DictReader(fh))
    hitch_rows = []
    hp = pathlib.Path(hitch_path) if hitch_path else (GAME_DIR / 'sekiro_hitches.csv')
    if hp.exists():
        try:
            with open(hp, 'r', encoding='utf-8', errors='replace') as hh:
                lines = [ln for ln in hh if ln.strip() and not ln.lstrip().startswith('#')]
            hitch_rows = list(csv.DictReader(lines))
        except Exception:
            pass
    fp = pathlib.Path(forensics_path) if forensics_path else (LOG_DIR / 'last_crash_forensics.log')
    report_data = t2.generate_pid_scoped_reports(
        all_rows,
        hitch_rows=hitch_rows,
        forensics_path=fp,
        session_start_epoch_s=session_start_epoch_s,
        expected_launch_id=expected_launch_id,
        profile=profile,
    )
    report_data['csv_file'] = csv_path.name
    stem = csv_path.stem.replace('telemetry_', '')
    json_out = REPORT_DIR / f'report_v2_{stem}.json'
    md_out = REPORT_DIR / f'report_v2_{stem}.md'
    json_out.write_text(json.dumps(report_data, indent=2), encoding='utf-8')
    md = [
        f'# Sekiro Telemetry v2 Report: `{csv_path.name}`',
        f'- **Schema:** `v{report_data["schema_version"]}` | **Profile:** `{profile}` | **Status:** `{report_data["status"]}` | **Forensics:** `{report_data["forensics_status"]}`',
    ]
    for lkey, lr in report_data['launch_reports'].items():
        c = lr['counters']
        md.extend([
            '',
            f'## Launch `{lr["launch_id"]}` | PID `{lr["sekiro_pid"]}` ({lr["status"]}, `{lr["active_unique_rows"]}` unique rows)',
            f'- **Daemon Session IDs:** `{", ".join(lr["daemon_session_ids"]) or "legacy"}`',
            f'- **FPS:** `p50={lr["fps"]["p50"]} | mean={lr["fps"]["mean"]} | min={lr["fps"]["min"]}` (`>=59`: `{lr["fps"]["ge_59_pct"]}%`, `>=55`: `{lr["fps"]["ge_55_pct"]}%`)',
            f'- **Tails:** `p99_p50={lr["p99_ms_p50"]} ms | 1%_low_p50={lr["one_pct_low_p50"]} | 0.1%_low_p50={lr["point1_pct_low_p50"]} | max={lr["max_ms_max"]} ms`',
            f'- **VRAM max:** `{lr["vram_max_mb"]} MB`',
            f'- **Guards & Drops:** `setter={c["setter_sanitized"]} ctx_blocked={c["ctx_blocked"]} veh_l1={c["veh_l1"]} veh_l2={c["veh_l2"]} missed_seqs={c["perf_missed_seqs"]} ring_ov={c["ring_overflow_cnt"]} tail_ev={c["tail_evicted_cnt"]} hitch_drop={c["hitch_dropped_cnt"]} seq_ov={c["seq_overflow_cnt"]} qpc_discont={c["qpc_discont_cnt"]} freezes={c["freeze_count"]}`',
        ])
    md_out.write_text('\n'.join(md) + '\n', encoding='utf-8')
    return md_out

def sleep_interruptible(seconds):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if STOP_FILE.exists():
            return False
        time.sleep(min(0.5, max(0.05, deadline - time.monotonic())))
    return not STOP_FILE.exists()

def cmd_status():
    if not PID_FILE.exists():
        print('STATUS: NOT RUNNING (no daemon.pid found)')
        return 1
    txt = PID_FILE.read_text(encoding='utf-8', errors='replace').strip().splitlines()
    pid = int(txt[0]) if txt else 0
    alive = psutil.pid_exists(pid)
    print(f'STATUS: {"RUNNING" if alive else "STALE (exited)"} PID={pid}')
    for ln in txt[1:]:
        print(' ', ln)
    if LATEST_PTR.exists():
        print('Latest files:', LATEST_PTR.read_text(encoding='utf-8', errors='replace').strip())
    return 0 if alive else 1

def cmd_stop():
    if not PID_FILE.exists():
        print('No active daemon.pid found.')
        return 0
    pid = int(PID_FILE.read_text(encoding='utf-8', errors='replace').splitlines()[0])
    if not psutil.pid_exists(pid):
        PID_FILE.unlink(missing_ok=True)
        print(f'Cleaned stale daemon.pid (PID {pid} was not running).')
        return 0
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    STOP_FILE.write_text(f'stop requested at {time.strftime("%Y-%m-%d %H:%M:%S")}\n', encoding='utf-8')
    for _ in range(25):
        if not psutil.pid_exists(pid):
            break
        time.sleep(0.2)
    alive = psutil.pid_exists(pid)
    if alive:
        try:
            psutil.Process(pid).terminate()
            time.sleep(0.5)
            alive = psutil.pid_exists(pid)
        except Exception:
            pass
    STOP_FILE.unlink(missing_ok=True)
    if not alive:
        PID_FILE.unlink(missing_ok=True)
    print(f'Stop result: PID={pid} running={alive}')
    if LATEST_PTR.exists():
        print('Logs:', LATEST_PTR.read_text(encoding='utf-8', errors='replace').strip())
    return 0

def main():
    ap = argparse.ArgumentParser(description='Sekiro Deep Telemetry v2 Daemon')
    ap.add_argument('--once', action='store_true', help='Collect one sample and exit cleanly')
    ap.add_argument('--status', action='store_true', help='Print daemon status')
    ap.add_argument('--stop', action='store_true', help='Gracefully stop running daemon')
    ap.add_argument('--report', type=str, default='', help='Generate post-session .md/.json report from a telemetry CSV')
    ap.add_argument('--log', type=str, default='', help='Optional events log path paired with --report')
    ap.add_argument('--interval', type=float, default=2.0, help='Active sampling interval (seconds)')
    ap.add_argument('--idle-interval', type=float, default=5.0, help='Idle interval when sekiro.exe is closed')
    ap.add_argument('--max-hours', type=float, default=12.0, help='Safety auto-exit limit in hours')
    ap.add_argument('--commit-guard', action=argparse.BooleanOptionalAction, default=True,
                    help='Terminate sekiro.exe safely if private commit runs away to protect PC from hard lock')
    ap.add_argument('--max-sekiro-priv-mb', type=float, default=12288.0,
                    help='Hard private-commit limit (MB) for sekiro.exe runaway guard (default 12288 MB = 12 GB)')
    args = ap.parse_args()

    if args.report:
        out = generate_session_report(args.report, args.log or None)
        print('REPORT_OK:', out if out else 'NO_ACTIVE_ROWS')
        sys.exit(0 if out else 1)
    if args.status:
        sys.exit(cmd_status())
    if args.stop:
        sys.exit(cmd_stop())

    LOG_DIR.mkdir(parents=True, exist_ok=True)
    SNAP_DIR.mkdir(parents=True, exist_ok=True)
    REPORT_DIR.mkdir(parents=True, exist_ok=True)

    if not args.once:
        if not acquire_singleton_mutex():
            print('Sekiro telemetry daemon is already running.')
            sys.exit(0)
        STOP_FILE.unlink(missing_ok=True)

    stamp = time.strftime('%Y%m%d_%H%M%S')
    session_id = t2.generate_session_id()
    csv_path = LOG_DIR / ('test_once_v2.csv' if args.once else f'telemetry_v2_{stamp}.csv')
    perf_stream_path = LOG_DIR / ('test_once_perf_stream_v2.csv' if args.once else f'perf_stream_v2_{stamp}.csv')
    log_path = LOG_DIR / ('test_once_v2.log' if args.once else f'events_v2_{stamp}.log')
    if not args.once:
        t2.write_active_daemon_json_atomic(ACTIVE_DAEMON_FILE, session_id, os.getpid(), time.time())

    pdh_mon = DeepPdhMonitor()
    psutil.cpu_percent(None, percpu=True)
    perf_reader = t2.PerfStreamReader(expected_daemon_session_id=session_id)
    bg_tracker = t2.FixedWindowBgTracker(window_s=10.0)
    perf_stream_f = open(perf_stream_path, 'w', newline='', encoding='utf-8')
    perf_stream_wr = csv.writer(perf_stream_f)
    perf_stream_wr.writerow(['poll_timestamp', 'poll_mono_s', 'sekiro_pid', *t2.PERF_V2_COLS, 'perf_is_new', 'perf_missed_seqs', 'session_mismatch'])

    header = [
        'timestamp', 'elapsed_s', 'daemon_session_id', 'launch_id', 'seq_id', 'perf_is_new', 'perf_missed_seqs', 'session_mismatch',
        'sekiro_pid', 'sekiro_cpu_pct', 'sekiro_rss_mb', 'sekiro_pf_delta', 'sekiro_threads',
        'sys_cpu_pct', 'pcore_pct', 'ecore_pct', 'pcore_perf_pct', 'pcore_mhz_est', 'ecore_perf_pct', 'ecore_mhz_est',
        'ram_avail_mb', 'gpu_util_pct', 'gpu_mem_ctrl_pct', 'vram_used_mb', 'gpu_power_w', 'gpu_temp_c',
        'gpu_clk_mhz', 'gpu_mem_clk_mhz', 'gpu_pstate', 'gpu_throt', 'power_plan',
        'perf_elapsed_s', 'qpc_discont_cnt', 'perf_frames', 'avg_fps', 'avg_ms', 'p99_ms', 'p99_valid',
        'one_pct_low_fps', 'low1_valid', 'point1_pct_low_fps', 'low01_valid', 'max_ms',
        'setter_sanitized', 'ctx_blocked', 'veh_l1', 'veh_l2',
        'ring_overflow_cnt', 'tail_evicted_cnt', 'hitch_dropped_cnt', 'seq_overflow_cnt',
        'commit_used_mb', 'commit_limit_mb', 'np_pool_mb',
        'sekiro_io_read_mbs', 'sekiro_ctx_sw_s', 'disk_read_mbs', 'disk_read_lat_ms', 'disk_busy_pct',
        'hard_pf_s', 'ctx_sw_s', 'iris_gpu_pct', 'dwm_iris_pct', 'sekiro_iris_pct',
        'iris_shared_mb', 'mx550_shared_mb',
        'work_ms', 'upscale_ms', 'pace_wait_ms', 'present_ms', 'other_overhead_ms', 'hotkey_io_ms', 'upscale_mode',
        'top_bg_proc', 'bg_window_s', 'top_iris_proc', 'sekiro_priv_mb'
    ]

    if not args.once:
        PID_FILE.write_text(f'{os.getpid()}\nstarted={time.strftime("%Y-%m-%d %H:%M:%S")}\ncsv={csv_path}\nlog={log_path}\n', encoding='utf-8')
        LATEST_PTR.write_text(f'{csv_path} | {log_path}', encoding='utf-8')
        log_event(log_path, f'Daemon v2 started PID={os.getpid()} active={args.interval}s idle={args.idle_interval}s pin={_PIN_STATUS} commit_guard={args.commit_guard}/{args.max_sekiro_priv_mb:.0f}MB luids={pdh_mon.luids}')

    f = open(csv_path, 'w', newline='', encoding='utf-8')
    wr = csv.writer(f)
    wr.writerow(header)
    f.flush()
    try:
        os.fsync(f.fileno())
    except Exception:
        pass

    t0 = time.monotonic()
    max_s = args.max_hours * 3600.0
    proc = None
    was_running = False
    prev_pf = None
    prev_io_bytes = None
    prev_ctx_sw = None
    prev_proc_ts = None
    sekiro_start_wall = None
    sekiro_start_epoch = None
    last_dip_diag_ts = 0.0
    last_mem_warn_ts = 0.0
    last_guard_snap_ts = 0.0
    last_guard_pid = 0
    next_deadline = time.monotonic()
    last_snaps = {}
    reported_session = False
    sync_cnt = 0
    bg_cpu_cache = {}
    mod_log_file = GAME_DIR / 'modengine_load.log'
    init_log_pos = mod_log_file.stat().st_size if (mod_log_file.exists() and find_sekiro(None) is None) else 0
    state = {'log_pos': init_log_pos, 'sanitized': 0, 'veh': 0}

    try:
        while True:
            step_s = 0.4 if args.once else (args.interval if was_running else args.idle_interval)
            next_deadline += step_s
            wait_s = next_deadline - time.monotonic()
            if wait_s < 0.0:
                # Re-anchor cleanly if a cycle overran (e.g. sleep/resume or heavy system stall)
                next_deadline = time.monotonic()
                wait_s = 0.05
            if not sleep_interruptible(wait_s):
                log_event(log_path, 'Stop signal detected; shutting down cleanly.')
                break

            now_mono = time.monotonic()
            now_s = round(now_mono - t0, 2)
            per_cpu = psutil.cpu_percent(None, percpu=True)
            sys_cpu = round(sum(per_cpu) / max(1, len(per_cpu)), 1)
            pcore_pct = round(sum(per_cpu[:4]) / 4.0, 1) if len(per_cpu) >= 4 else sys_cpu
            ecore_pct = round(sum(per_cpu[4:]) / max(1, len(per_cpu[4:])), 1) if len(per_cpu) > 4 else 0.0
            ram_avail = round(psutil.virtual_memory().available / 1048576.0, 1)

            proc = find_sekiro(proc)
            s_priv_mb = 0.0
            if proc is not None:
                if not was_running:
                    was_running = True
                    reported_session = False
                    sekiro_start_wall = time.strftime('%Y-%m-%d %H:%M:%S')
                    sekiro_start_epoch = time.time()
                    prev_pf = None
                    prev_io_bytes = None
                    prev_ctx_sw = None
                    prev_proc_ts = None
                    bg_tracker.prime(now_mono, collect_bg_cpu_totals())
                    can_kill, kill_err = can_terminate_pid(proc.pid)
                    log_event(log_path, f'Sekiro started (PID={proc.pid}, daemon_session_id={session_id}, scheme={get_power_scheme()}, guard_can_terminate={can_kill}, guard_err={kill_err})')
                    if args.commit_guard and not can_kill:
                        log_event(log_path, f'COMMIT_GUARD_WARNING pid={proc.pid} lacks PROCESS_TERMINATE (winerror={kill_err}): likely elevated sekiro.exe vs non-elevated daemon. Guard can DETECT & snapshot, but CANNOT kill.')
                try:
                    s_cpu = round(proc.cpu_percent(None) / max(1, psutil.cpu_count()), 1)
                    mi = proc.memory_info()
                    s_rss = round(mi.rss / 1048576.0, 1)
                    s_priv_mb = round(getattr(mi, 'private', getattr(mi, 'vms', 0)) / 1048576.0, 1)
                    cur_pf = getattr(mi, 'num_page_faults', 0)
                    pf_delta = 0 if prev_pf is None else max(0, cur_pf - prev_pf)
                    prev_pf = cur_pf
                    s_thr = proc.num_threads()
                    s_pid = proc.pid
                    io = proc.io_counters()
                    cs = proc.num_ctx_switches()
                    cur_cs = cs.voluntary + cs.involuntary
                    dt_p = max(0.2, now_mono - prev_proc_ts) if prev_proc_ts is not None else 0.0
                    s_io_mbs = round(max(0, io.read_bytes - prev_io_bytes) / 1048576.0 / dt_p, 2) if (prev_io_bytes is not None and dt_p > 0) else 0.0
                    s_cs_s = round(max(0, cur_cs - prev_ctx_sw) / dt_p, 1) if (prev_ctx_sw is not None and dt_p > 0) else 0.0
                    prev_io_bytes = io.read_bytes
                    prev_ctx_sw = cur_cs
                    prev_proc_ts = now_mono
                except Exception:
                    s_pid, s_cpu, s_rss, pf_delta, s_thr, s_io_mbs, s_cs_s, s_priv_mb = 0, 0.0, 0.0, 0, 0, 0.0, 0.0, 0.0
            else:
                if was_running:
                    was_running = False
                    prev_pf = prev_io_bytes = prev_ctx_sw = prev_proc_ts = None
                    log_event(log_path, 'Sekiro exited; archiving session logs, checking EventLog & building report')
                    tail_modengine_log(state, log_path)
                    last_snaps = snapshot_session_files(log_path)
                    check_win_crashes(log_path, sekiro_start_wall)
                    f.flush()
                    perf_stream_f.flush()
                    rpt = generate_session_report(csv_path, log_path, last_snaps.get('sekiro_hitches'), last_snaps.get('crash_forensics'), expected_launch_id=perf_reader.active_launch_id, session_start_epoch_s=sekiro_start_epoch)
                    sekiro_start_wall = None
                    sekiro_start_epoch = None
                    reported_session = True
                    if rpt:
                        log_event(log_path, f'Report generated -> reports/{rpt.name}')
                s_pid, s_cpu, s_rss, pf_delta, s_thr, s_io_mbs, s_cs_s = 0, 0.0, 0.0, 0, 0, 0.0, 0.0

            (p_perf, p_mhz, e_perf, e_mhz,
             disk_mbs, disk_lat, disk_busy, hard_pf, ctx_sw,
             iris_pct, dwm_iris_pct, sek_iris_pct, iris_shared, mx550_shared, top_iris) = pdh_mon.sample(s_pid)

            tail_modengine_log(state, log_path)
            gpu_u, mem_u, vram_mb, pwr_w, temp_c, clk_mhz, mclk_mhz, pstate, th_str = read_nvml()
            plan = get_power_scheme()
            commit_used, commit_limit, np_pool = get_commit_info()
            wall_ts = time.strftime('%Y-%m-%d %H:%M:%S')

            new_perf_recs = []
            if s_pid > 0:
                new_perf_recs, p_ev = perf_reader.read_new_records(GAME_DIR / 'sekiro_perf.csv')
                for pr in new_perf_recs:
                    perf_stream_wr.writerow([wall_ts, now_s, s_pid, *[pr.get(c, '') for c in t2.PERF_V2_COLS], pr.get('perf_is_new', 0), pr.get('perf_missed_seqs', 0), pr.get('session_mismatch', 0)])
                if new_perf_recs:
                    perf_stream_f.flush()
                if p_ev['session_mismatch']:
                    got_dsid = new_perf_recs[-1].get('daemon_session_id', '') if new_perf_recs else ''
                    log_event(log_path, f'DAEMON_SESSION_MISMATCH expected={session_id} got={got_dsid} launch_id={perf_reader.active_launch_id}')
                if p_ev['missed_seqs'] > 0:
                    log_event(log_path, f'PERF_SEQ_GAP missed={p_ev["missed_seqs"]} last_seq={perf_reader.last_seq_id}')
            lp = new_perf_recs[-1] if new_perf_recs else (perf_reader.last_record if s_pid > 0 else None)
            if lp and not new_perf_recs:
                lp = dict(lp)
                lp['perf_is_new'] = 0
                lp['perf_missed_seqs'] = 0

            # Fixed-window 10s background CPU tracker (independent of dip events)
            if s_pid > 0:
                bg_tracker.maybe_update(now_mono, collect_bg_cpu_totals(), exclude_pids=(s_pid, os.getpid()))
            top_bg_str = bg_tracker.format_top()

            g = (lambda k, d='': lp.get(k, d) if lp else d)

            if args.commit_guard and not args.once and s_pid > 0 and proc is not None:
                runaway_hard = (s_priv_mb >= args.max_sekiro_priv_mb)
                runaway_combo = (commit_limit > 0 and (commit_used / commit_limit) >= 0.95 and ram_avail <= 512.0 and s_priv_mb >= 9500.0)
                if runaway_hard or runaway_combo:
                    reason = f'priv={s_priv_mb:.1f}MB>={args.max_sekiro_priv_mb:.0f}MB' if runaway_hard else f'combo commit={commit_used:.0f}/{commit_limit:.0f}MB ram_avail={ram_avail:.1f}MB priv={s_priv_mb:.1f}MB'
                    should_snap = (s_pid != last_guard_pid) or ((now_mono - last_guard_snap_ts) >= 10.0)
                    if should_snap:
                        last_guard_pid = s_pid
                        last_guard_snap_ts = now_mono
                        log_event(log_path, f'RUNAWAY_GUARD_KILL pid={s_pid} reason={reason} last_seq={g("seq_id")} san={g("setter_sanitized")} ctx_blk={g("ctx_blocked")} top_commit_mb={top_mem_consumers()}')
                        snapshot_session_files(log_path)
                    try:
                        if not proc.is_running():
                            log_event(log_path, f'RUNAWAY_GUARD_KILL skipped: pid={s_pid} already exited')
                        else:
                            proc.terminate()
                            try:
                                proc.wait(timeout=2.0)
                            except psutil.TimeoutExpired:
                                proc.kill()
                            log_event(log_path, f'RUNAWAY_GUARD_KILL completed pid={s_pid}')
                    except Exception as ke:
                        werr = getattr(ke, 'winerror', None)
                        log_event(log_path, f'RUNAWAY_GUARD_KILL err_type={type(ke).__name__} winerror={werr} err={ke}')

            if commit_limit > 0 and (commit_used / commit_limit) >= 0.88 and (now_mono - last_mem_warn_ts) >= 30.0:
                last_mem_warn_ts = now_mono
                log_event(
                    log_path,
                    f'MEM_WARN commit={commit_used:.0f}/{commit_limit:.0f}MB ({100.0*commit_used/commit_limit:.1f}%) '
                    f'np_pool={np_pool:.0f}MB ram_avail={ram_avail}MB top_commit_mb={top_mem_consumers()}'
                )

            if s_pid > 0 and lp and lp.get('avg_fps'):
                try:
                    fps_val = float(lp['avg_fps'])
                    max_ms_val = float(lp['max_ms']) if lp.get('max_ms') else 0.0
                    pres_val = float(lp['present_ms']) if lp.get('present_ms') else 0.0
                    if (0.1 < fps_val < 56.0 or max_ms_val >= 35.0 or pres_val >= 5.0 or iris_pct >= 35.0) and (now_mono - last_dip_diag_ts) >= 10.0:
                        last_dip_diag_ts = now_mono
                        log_event(
                            log_path,
                            f'DIP seq={lp.get("seq_id")} fps={fps_val:.1f} 1%={lp.get("one_pct_low_fps")} p99={lp.get("p99_ms")}ms max={max_ms_val:.1f}ms '
                            f'split=(work={lp.get("work_ms")},up={lp.get("upscale_ms")},wait={lp.get("pace_wait_ms")},pres={lp.get("present_ms")},oth={lp.get("other_overhead_ms")}) '
                            f'mx550={gpu_u}%/{clk_mhz}MHz/{pwr_w}W/{temp_c}C/{th_str} vram={vram_mb}MB(sh={mx550_shared}MB) '
                            f'iris={iris_pct}%(dwm={dwm_iris_pct}%,sek={sek_iris_pct}%,top={top_iris}) '
                            f'disk={disk_mbs}MB/s@{disk_lat}ms hpf={hard_pf}/s pclk={p_mhz}MHz bg_10s={bg_tracker.last_top}'
                        )
                except Exception:
                    pass

            row = [
                wall_ts, now_s, session_id, g('launch_id'), g('seq_id'), g('perf_is_new', 0), g('perf_missed_seqs', 0), g('session_mismatch', 0),
                s_pid, s_cpu, s_rss, pf_delta, s_thr,
                sys_cpu, pcore_pct, ecore_pct, p_perf, p_mhz, e_perf, e_mhz,
                ram_avail, gpu_u, mem_u, vram_mb, pwr_w, temp_c,
                clk_mhz, mclk_mhz, pstate, th_str, plan,
                g('qpc_rel_s'), g('qpc_discont_cnt', 0), g('frames'), g('avg_fps'), g('avg_ms'), g('p99_ms'), g('p99_valid', 0),
                g('one_pct_low_fps'), g('low1_valid', 0), g('point1_pct_low_fps'), g('low01_valid', 0), g('max_ms'),
                g('setter_sanitized', state['sanitized'] if s_pid > 0 else 0), g('ctx_blocked', 0), g('veh_l1', state['veh'] if s_pid > 0 else 0), g('veh_l2', 0),
                g('ring_overflow_cnt', 0), g('tail_evicted_cnt', 0), g('hitch_dropped_cnt', 0), g('seq_overflow_cnt', 0),
                commit_used, commit_limit, np_pool,
                s_io_mbs, s_cs_s, disk_mbs, disk_lat, disk_busy,
                hard_pf, ctx_sw, iris_pct, dwm_iris_pct, sek_iris_pct,
                iris_shared, mx550_shared,
                g('work_ms'), g('upscale_ms'), g('pace_wait_ms'), g('present_ms'), g('other_overhead_ms'), g('hotkey_io_ms'), g('upscale_mode_name'),
                top_bg_str, bg_tracker.last_dt_s, top_iris, s_priv_mb
            ]
            wr.writerow(row)
            f.flush()
            sync_cnt += 1
            if sync_cnt % 5 == 0:
                try:
                    os.fsync(f.fileno())
                except Exception:
                    pass

            if args.once:
                print('ONCE_OK_COLS:', len(row), 'ONCE_OK:', dict(zip(header, row)))
                break
            if now_s >= max_s:
                log_event(log_path, f'Reached max-hours ({args.max_hours}h); exiting cleanly.')
                break
    finally:
        f.close()
        perf_stream_f.close()
        pdh_mon.close()
        if not args.once:
            ACTIVE_DAEMON_FILE.unlink(missing_ok=True)
        if not args.once and not reported_session:
            try:
                rpt = generate_session_report(csv_path, log_path, last_snaps.get('sekiro_hitches'), last_snaps.get('crash_forensics'), expected_launch_id=perf_reader.active_launch_id, session_start_epoch_s=sekiro_start_epoch)
                if rpt:
                    log_event(log_path, f'Final Report generated -> reports/{rpt.name}')
            except Exception:
                pass
        if nvml:
            try:
                nvml.nvmlShutdown()
            except Exception:
                pass
        if not args.once:
            PID_FILE.unlink(missing_ok=True)
            STOP_FILE.unlink(missing_ok=True)
            release_singleton_mutex()

if __name__ == '__main__':
    main()
