set pagination off
set confirm off
set remotetimeout 30
target remote :1234
python
import gdb, os, subprocess
INJ = os.environ.get("A083_INJECT", "tools/guest-diag/vdisp/a083_inject.py")
def ureg(name):
    return int(gdb.parse_and_eval('(unsigned long)%s' % name)) & 0xffffffffffffffff
class ClassListBP(gdb.Breakpoint):
    def stop(self):
        try:
            rdi = ureg('$rdi')          # struct pt_regs *
            cmd = int(gdb.parse_and_eval('*(unsigned int*)0x%x' %
                                         ((rdi + 0x68) & 0xffffffffffffffff)))
            # The nvidia RM control ioctl is 0xc020462a, not raw 0x2a.
            if (cmd & 0xff) != 0x2a:
                return False
            arg = int(gdb.parse_and_eval('*(unsigned long*)0x%x' %
                                         ((rdi + 0x60) & 0xffffffffffffffff)))
            if arg < 0x10000:
                return False
            rmcmd = int(gdb.parse_and_eval('*(unsigned int*)0x%x' % (arg + 8)))
            if rmcmd != 0x800292:
                return False
            print('A083 CLASSLIST-IOCTL arg=0x%x' % arg, flush=True)
            subprocess.run(['python3', INJ, '--all', '--window', '--vgpu-gate2'],
                           check=False)
            return False
        except gdb.error:
            return False
ClassListBP('*0xffffffff9d51adb0', gdb.BP_HARDWARE_BREAKPOINT)
end
continue
