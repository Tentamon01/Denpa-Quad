"""One hard memory budget of 3 GB (and low priority) for EVERYTHING this project runs: a named Windows job object that all tools join, so commands running at the same time share
the same 3 GB. Beyond it an allocation fails instead of slowing the PC down. limit.apply() joins it; children are in it too.
From a shell: python tools/limit.py <program> <arguments...>"""
import ctypes, os, sys
from ctypes import wintypes as w
_job = None
def apply(mb=3000, total=3000, name="Local\\denpa_memory_budget"):
    global _job
    if sys.platform != 'win32' or _job: return
    class Basic(ctypes.Structure): _fields_ = [('a', ctypes.c_int64), ('b', ctypes.c_int64), ('LimitFlags', w.DWORD), ('c', ctypes.c_size_t), ('d', ctypes.c_size_t), ('e', w.DWORD), ('f', ctypes.c_size_t), ('PriorityClass', w.DWORD), ('g', w.DWORD)]
    class Ext(ctypes.Structure): _fields_ = [('Basic', Basic), ('io', ctypes.c_uint64 * 6), ('ProcessMemoryLimit', ctypes.c_size_t), ('JobMemoryLimit', ctypes.c_size_t), ('p', ctypes.c_size_t), ('q', ctypes.c_size_t)]
    k = ctypes.WinDLL('kernel32', use_last_error=True); k.CreateJobObjectW.restype = w.HANDLE; k.CreateJobObjectW.argtypes = [ctypes.c_void_p, w.LPCWSTR]
    k.SetInformationJobObject.argtypes = [w.HANDLE, ctypes.c_int, ctypes.c_void_p, w.DWORD]; k.AssignProcessToJobObject.argtypes = [w.HANDLE, w.HANDLE]; k.GetCurrentProcess.restype = w.HANDLE
    k.IsProcessInJob.argtypes = [w.HANDLE, w.HANDLE, ctypes.POINTER(w.BOOL)]; j = k.CreateJobObjectW(None, name); inside = w.BOOL()
    if not j: sys.exit('memory limit could not be set')
    k.IsProcessInJob(k.GetCurrentProcess(), j, ctypes.byref(inside)); os.environ['DENPA_LIMITED'] = '1'
    if inside: _job = j; return
    i = Ext(); i.Basic.LimitFlags = 0x100 | 0x20 | (0x200 if total else 0); i.Basic.PriorityClass = 0x4000       # process memory, priority class (below normal), job memory
    i.ProcessMemoryLimit = mb << 20; i.JobMemoryLimit = (total or 0) << 20
    if not k.SetInformationJobObject(j, 9, ctypes.byref(i), ctypes.sizeof(i)) or not k.AssignProcessToJobObject(j, k.GetCurrentProcess()): sys.exit(f'memory limit could not be set (error {ctypes.get_last_error()})')
    _job = j
if __name__ == '__main__':
    import subprocess
    apply(); sys.exit(subprocess.run(sys.argv[1:]).returncode)
