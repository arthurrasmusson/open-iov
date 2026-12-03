# gate-init.gdb - patch the guest A083 gate before the nvidia module init runs.
#
# Usage (host, QEMU gdbstub on :1234):
#   GATE_DOINIT=0x<do_init_module from guest /proc/kallsyms> \
#   GATE_LOG=/tmp/gate-init.log \
#   gdb -q -nx -batch -x gate-init.gdb
#
# On the nvidia module's do_init_module stop it reads mod->mem[0].base
# (name at +24, mem[0].base at +320 on 6.8) and writes
# mov eax,1; ret over base+0x5b6350 (_nv029353rm), after verifying
# the endbr64 prologue.  GATE_OFF overrides the gate offset.

set pagination off
set confirm off
set remotetimeout 30
set schedule-multiple on
target remote :1234
python
import gdb, os

DOINIT = int(os.environ["GATE_DOINIT"], 0)
GATE_OFF = int(os.environ.get("GATE_OFF", "0x5b6350"), 0)
LOG = os.environ.get("GATE_LOG", "/tmp/opencode/vdisp/gate-init.log")
NAME_OFF = 24
MEM0_OFF = 320          # struct module: mem[0].base (6.8 module_memory layout)

def log(s):
    with open(LOG, "a") as f:
        f.write(s + "\n")

def rd(addr, n):
    return gdb.selected_inferior().read_memory(addr, n).tobytes()

class GateInitBP(gdb.Breakpoint):
    def stop(self):
        try:
            mod = int(gdb.parse_and_eval("$rdi")) & 0xffffffffffffffff
            name = rd(mod + NAME_OFF, 16).split(b"\0")[0]
            if name != b"nvidia":
                return False
            base = int.from_bytes(rd(mod + MEM0_OFF, 8), "little")
            gate = base + GATE_OFF
            before = rd(gate, 8)
            log("MOD nvidia base=0x%x gate=0x%x before=%s" %
                (base, gate, before.hex()))
            if before[:4] != b"\xf3\x0f\x1e\xfa":
                log("GATE-MISMATCH refuse patch")
                return True
            gdb.selected_inferior().write_memory(gate, b"\xb8\x01\x00\x00\x00\xc3")
            after = rd(gate, 6)
            log("GATE-PATCH after=%s ok=%s" % (after.hex(), after[:6] == b"\xb8\x01\x00\x00\x00\xc3"))

            # NVA080 VgpuApi constructor (vgpuapiConstruct_IMPL, _nv057435rm
            # at base+0xf7f10): its IS_VIRTUAL(pGpu) check returns
            # NV_ERR_NOT_SUPPORTED (0x56) on this pass-through guest, so the
            # X driver's A080 device-handle allocation fails and the virtual
            # display HAL tears down.  The A080 control handlers themselves
            # do not test IS_VIRTUAL; only construct/destruct do.  NOP the
            # two-byte conditional (je +0x29) so the handle is constructed.
            vgpuapi_off = int(os.environ.get("VGPUAPI_OFF", "0xf7f2e"), 0)
            vg = base + vgpuapi_off
            vb = rd(vg, 2)
            log("VGPUAPI gate=0x%x before=%s" % (vg, vb.hex()))
            if vb == b"\x74\x29":
                gdb.selected_inferior().write_memory(vg, b"\x90\x90")
                log("VGPUAPI-PATCH after=%s ok=%s" % (rd(vg, 2).hex(), rd(vg, 2) == b"\x90\x90"))
            else:
                log("VGPUAPI-MISMATCH refuse patch")
            return True
        except Exception as e:
            log("BP-ERR %s" % e)
            return False

GateInitBP("*0x%x" % DOINIT, gdb.BP_HARDWARE_BREAKPOINT)
log("ARMED do_init_module=0x%x gate_off=0x%x" % (DOINIT, GATE_OFF))
try:
    gdb.execute("continue")
    log("STOPPED")
except Exception as e:
    log("CONT-ERR %s" % e)
try:
    gdb.execute("detach")
except Exception as e:
    log("DETACH-ERR %s" % e)
log("END")
end
quit
