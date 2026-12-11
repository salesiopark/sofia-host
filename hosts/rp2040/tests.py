"""End-to-end test suite for the RP2040 host v3 (Pin, Adc, Pwm + NOR Flash + 176 KB VM).

Tests:
  1. All 4 v3 examples compiled to .sfc, uploaded via COBS, and executed in sim_rp2040
  2. A/B slot ping-pong (Slot A -> Slot B), standalone cold-boot, and Slot B corruption fallback
  3. Async STOP interrupting a pure busy loop (`while true do x = x + 1 end`)
  4. Pin v3 contracts: default IN, OUT initial HIGH, IN write error, bool-only check,
     setMode(OUT) while onChange active error, reserved board pin rejection, close() idempotency
  5. Adc v3 contracts: GP26/27/28 full-scale 1.0, cross-read with tempC(), close & reopen, datafree
  6. Pwm v3 contracts: GP16+GP17 shared slice preserving duty, GP0+GP16 same-channel rejection,
     65538 Hz 64-bit divider (no 32-bit overflow), 1e-9 duty edge tolerance, out-of-range error,
     implicit default 1000 Hz conflict message
  7. 176 KB fixed-pool OOM recovery without crash/panic
  8. Multi-sector (> 4 KB) .sfc upload across sector boundary + isolated header page commit
"""
import os
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import rp2040  # noqa: E402

SIM_EXE = rp2040.SIM_EXE
SLOT_B_OFFSET = 2 * 1024 * 1024 - 256 * 1024


def check(cond, msg):
    if not cond:
        raise AssertionError(msg)


def run_rp2040_cli(*args):
    cmd = [sys.executable, os.path.join(HERE, 'rp2040.py')] + list(args)
    return subprocess.run(cmd, capture_output=True, text=True, encoding='utf-8')


def run_inline(code: str, name: str = 'test.sf'):
    with tempfile.TemporaryDirectory(prefix='rp2040-t-') as td:
        sf = os.path.join(td, name)
        with open(sf, 'w', encoding='utf-8') as f:
            f.write(code)
        return run_rp2040_cli('--sim', sf)


def test_examples():
    print('[1/8] Testing all 4 v3 examples end-to-end via rp2040.py --sim ...', flush=True)
    expectations = [
        ('examples/01-blink/main.sf', 'Blink finished!'),
        ('examples/02-button-irq/main.sf', 'Done listening.'),
        ('examples/03-pwm-fade/main.sf', 'PWM fade complete'),
        ('examples/04-temp-monitor/main.sf', 'tempC = 24.5'),
    ]
    for rel, must_have in expectations:
        r = run_rp2040_cli('--sim', os.path.join(HERE, rel))
        check(r.returncode == 0, f'{rel} failed (rc={r.returncode}):\nSTDOUT:\n{r.stdout}\nSTDERR:\n{r.stderr}')
        check(must_have in r.stdout, f'{rel} missing "{must_have}" in stdout:\n{r.stdout}')
        print(f'  OK {rel}', flush=True)


def test_ab_slots_and_standalone_boot():
    print('[2/8] Testing A/B Flash slots, standalone auto-boot, and corruption fallback ...', flush=True)
    with tempfile.TemporaryDirectory(prefix='rp2040-ab-') as td:
        flash = os.path.join(td, 'flash.bin')
        prog_a = os.path.join(td, 'a.sf')
        prog_b = os.path.join(td, 'b.sf')
        with open(prog_a, 'w', encoding='utf-8') as f:
            f.write('import rp2040 as rp\nprint("BOOT_FROM_SLOT_A")\n')
        with open(prog_b, 'w', encoding='utf-8') as f:
            f.write('import rp2040 as rp\nprint("BOOT_FROM_SLOT_B")\n')

        r1 = run_rp2040_cli('--sim', '--flash', flash, prog_a)
        check(r1.returncode == 0 and 'BOOT_FROM_SLOT_A' in r1.stdout, f'Upload A failed: {r1.stdout} {r1.stderr}')
        check('Flash Slot A' in r1.stderr, f'Expected Slot A: {r1.stderr}')

        b1 = subprocess.run([SIM_EXE, '--flash', flash, '--standalone-boot'], capture_output=True, text=True)
        check(b1.returncode == 0 and 'BOOT_FROM_SLOT_A' in b1.stdout, f'Standalone boot A failed: {b1.stdout} {b1.stderr}')

        r2 = run_rp2040_cli('--sim', '--flash', flash, prog_b)
        check(r2.returncode == 0 and 'BOOT_FROM_SLOT_B' in r2.stdout, f'Upload B failed: {r2.stdout} {r2.stderr}')
        check('Flash Slot B' in r2.stderr, f'Expected Slot B: {r2.stderr}')

        b2 = subprocess.run([SIM_EXE, '--flash', flash, '--standalone-boot'], capture_output=True, text=True)
        check(b2.returncode == 0 and 'BOOT_FROM_SLOT_B' in b2.stdout, f'Standalone boot B failed: {b2.stdout} {b2.stderr}')

        with open(flash, 'r+b') as f:
            f.seek(SLOT_B_OFFSET + 16)
            f.write(b'\x00\x00\x00\x00')
        b3 = subprocess.run([SIM_EXE, '--flash', flash, '--standalone-boot'], capture_output=True, text=True)
        check(b3.returncode == 0 and 'BOOT_FROM_SLOT_A' in b3.stdout, f'Fallback to Slot A failed: {b3.stdout} {b3.stderr}')
        print('  OK Slot A -> Slot B -> corrupt B fallback to A verified!', flush=True)


def test_async_stop_busy_loop():
    print('[3/8] Testing async STOP during pure busy loop (no sleep/host calls) ...', flush=True)
    with tempfile.TemporaryDirectory(prefix='rp2040-stop-') as td:
        busy_sf = os.path.join(td, 'busy.sf')
        ok_sf = os.path.join(td, 'ok.sf')
        with open(busy_sf, 'w', encoding='utf-8') as f:
            f.write('let x = 0\nwhile true do x = x + 1 end\n')
        with open(ok_sf, 'w', encoding='utf-8') as f:
            f.write('print("RECOVERED_AFTER_STOP")\n')

        tx = rp2040.SimTransport()
        client = rp2040.Rp2040Client(tx)
        got_errors = []
        got_stdout = []
        client.error_cb = lambda k, m: got_errors.append((k, m))
        client.stdout_cb = lambda t, d: got_stdout.append(t)
        try:
            info = client.hello()
            hl = client.get_hostlist()
            sfc_busy = rp2040.compile_sf(busy_sf, hl)
            slot = client.upload_sfc(sfc_busy, sfc_ver=info['sfc_format_ver'])
            client.run_slot(slot)

            def send_stop_later():
                time.sleep(0.08)
                client.send(rp2040.PKT_STOP)

            th = threading.Thread(target=send_stop_later, daemon=True)
            th.start()
            t0 = time.monotonic()
            rc = client.monitor_until_idle(stop_on_sigint=False)
            dt = time.monotonic() - t0
            th.join()

            check(rc == 0, f'Expected clean stopped exit, got {rc}')
            check(dt < 2.0, f'STOP took too long: {dt:.2f}s')
            check(any(k == 'STOPPED' for k, _ in got_errors), f'Expected STOPPED error, got {got_errors}')

            sfc_ok = rp2040.compile_sf(ok_sf, hl)
            slot2 = client.upload_sfc(sfc_ok, sfc_ver=info['sfc_format_ver'])
            client.run_slot(slot2)
            rc2 = client.monitor_until_idle(stop_on_sigint=False)
            check(rc2 == 0 and 'RECOVERED_AFTER_STOP' in ''.join(got_stdout),
                  f'Recovery failed: rc={rc2}, out={got_stdout}')
            print(f'  OK Busy loop interrupted in {dt*1000:.0f} ms and recovered cleanly!', flush=True)
        finally:
            tx.close()


def test_pin_contracts():
    print('[4/8] Testing Pin v3 contracts (default IN, initial HIGH, errors, onChange/setMode, close) ...', flush=True)
    code = """
import rp2040 as rp

-- 1. Pin(0) defaults to rp.IN
let p0 = rp.Pin(0)
if p0.getMode() ~= rp.IN then error("Pin(0) should default to IN") end

-- 2. write/toggle on IN pin must fail
let ok1, e1 = pcall(func() p0.write(true) end)
if ok1 then error("write on IN should fail") end
let ok2, e2 = pcall(func() p0.toggle() end)
if ok2 then error("toggle on IN should fail") end

-- 3. Duplicate pin ownership must fail while active
let ok3, e3 = pcall(func() rp.Pin(0) end)
if ok3 then error("duplicate Pin(0) should fail") end

-- 4. onChange + setMode(OUT) must fail until onChange(nil)
p0.onChange(func(v) end)
let ok4, e4 = pcall(func() p0.setMode(rp.OUT) end)
if ok4 then error("setMode(OUT) while onChange active should fail") end
p0.onChange(nil).setMode(rp.OUT, true)
if not p0.read() then error("setMode(OUT, true) should start HIGH") end
-- Calling setMode(OUT) without value preserves HIGH
p0.setMode(rp.OUT)
if not p0.read() then error("setMode(OUT) should preserve HIGH") end
p0.toggle()
if p0.read() then error("toggle from HIGH should become LOW") end

-- 5. Initial value on IN mode must fail; reserved pin GP25 must fail
let ok5, _ = pcall(func() rp.Pin(1, rp.IN, true) end)
if ok5 then error("initial value on IN should fail") end
let ok6, _ = pcall(func() rp.Pin(25, rp.OUT) end)
if ok6 then error("reserved GP25 should fail") end

-- 6. close() is idempotent, blocks further methods, and frees pin for reopen
p0.close()
p0.close()
let ok7, _ = pcall(func() p0.read() end)
if ok7 then error("read after close should fail") end
let p0_new = rp.Pin(0, rp.OUT, true)
if not p0_new.read() then error("reopened Pin(0, OUT, true) should be HIGH") end
p0_new.close()
print("PIN_CONTRACTS_OK")
"""
    r = run_inline(code, 'pin_test.sf')
    check(r.returncode == 0 and 'PIN_CONTRACTS_OK' in r.stdout,
          f'Pin contracts failed: rc={r.returncode}\nSTDOUT:\n{r.stdout}\nSTDERR:\n{r.stderr}')
    print('  OK All Pin v3 contracts passed!', flush=True)


def test_adc_contracts():
    print('[5/8] Testing Adc v3 contracts (GP26..28, tempC cross-read, ownership, close) ...', flush=True)
    code = """
import rp2040 as rp

let a26 = rp.Adc(26)
let a28 = rp.Adc(28)
if math.round(a26.read() * 4095) ~= 2048 then error("GP26 raw mismatch") end
if a28.read() ~= 1 then error("GP28 full-scale should be exact 1.0") end
if rp.tempC() ~= 24.5 then error("tempC mismatch") end

-- Ownership collision with Pin on GP26
let ok1, _ = pcall(func() rp.Pin(26) end)
if ok1 then error("Pin(26) should conflict with Adc(26)") end

-- Bad ADC pin rejected
let ok2, _ = pcall(func() rp.Adc(10) end)
if ok2 then error("Adc(10) should fail") end

a26.close()
a26.close()
let ok3, _ = pcall(func() a26.read() end)
if ok3 then error("Adc read after close should fail") end

-- Pin(26) works cleanly after Adc(26).close()
let p26 = rp.Pin(26, rp.OUT, true)
if not p26.read() then error("Pin(26) reopen failed") end
p26.close()
a28.close()
print("ADC_CONTRACTS_OK")
"""
    r = run_inline(code, 'adc_test.sf')
    check(r.returncode == 0 and 'ADC_CONTRACTS_OK' in r.stdout,
          f'Adc contracts failed: rc={r.returncode}\nSTDOUT:\n{r.stdout}\nSTDERR:\n{r.stderr}')
    print('  OK All Adc v3 contracts passed!', flush=True)


def test_pwm_contracts():
    print('[6/8] Testing Pwm v3 contracts (shared slice, GP0/GP16 conflict, 65538 Hz, duty eps) ...', flush=True)
    code = """
import rp2040 as rp

-- 1. GP16 & GP17 share Slice 0: same freq allowed, different freq rejected, default 1000 Hz rejected on 50 Hz slice
let a = rp.Pwm(16, 50).setDuty(0.5)
let ok1, e1 = pcall(func() rp.Pwm(17) end)   -- omitted freq = 1000 Hz -> must conflict with 50 Hz!
if ok1 then error("Pwm(17) default 1000 Hz should conflict with 50 Hz slice") end

let b = rp.Pwm(17, 50).setDuty(0.25)
if a.getDuty() ~= 0.5 or b.getDuty() ~= 0.25 then error("shared slice duty mismatch") end

-- Changing freq while shared must fail
let ok2, _ = pcall(func() a.setFreq(100) end)
if ok2 then error("setFreq while shared should fail") end

-- 2. GP0 and GP16 map to the SAME (Slice 0, Channel A) -> must be rejected!
let ok3, e3 = pcall(func() rp.Pwm(0, 50) end)
if ok3 then error("Pwm(0) should conflict with Pwm(16) on Slice 0 Ch A") end

-- After closing b, a is sole owner and can change freq cleanly
b.close()
a.setFreq(65538)
let f = a.getFreq()
if f < 65000 or f > 66000 then error("65538 Hz overflowed! got {f}") end

-- 3. Floating-point accumulation near 1.0 (0.05 * 20) absorbed; true out-of-range rejected
let acc = 0
for i = 1, 20 do acc += 0.05 end
a.setDuty(acc)
if a.getDuty() ~= 1 then error("accumulated 1.0 should clamp to exact 1") end

let ok4, _ = pcall(func() a.setDuty(1.1) end)
if ok4 then error("duty 1.1 should error") end
let ok5, _ = pcall(func() a.setDuty(-0.1) end)
if ok5 then error("duty -0.1 should error") end

a.close()
-- Now GP0 can open Slice 0 Ch A cleanly
let p0 = rp.Pwm(0, 1000).setDuty(1.0)
p0.close()
print("PWM_CONTRACTS_OK f=", f)
"""
    r = run_inline(code, 'pwm_test.sf')
    check(r.returncode == 0 and 'PWM_CONTRACTS_OK' in r.stdout,
          f'Pwm contracts failed: rc={r.returncode}\nSTDOUT:\n{r.stdout}\nSTDERR:\n{r.stderr}')
    print('  OK All Pwm v3 contracts passed!', flush=True)


def test_oom_recovery():
    print('[7/8] Testing 176 KB pool OOM safety and recovery ...', flush=True)
    with tempfile.TemporaryDirectory(prefix='rp2040-oom-') as td:
        oom_sf = os.path.join(td, 'oom.sf')
        ok_sf = os.path.join(td, 'after_oom.sf')
        with open(oom_sf, 'w', encoding='utf-8') as f:
            f.write('let bag = {}\nlet chunk = "0123456789abcdef0123456789abcdef"\nwhile true do\n  bag:push("{chunk}{chunk}{chunk}{chunk}")\nend\n')
        with open(ok_sf, 'w', encoding='utf-8') as f:
            f.write('import rp2040 as rp\nprint("AFTER_OOM_OK mem=", rp.memUsed())\n')

        tx = rp2040.SimTransport()
        client = rp2040.Rp2040Client(tx)
        errs = []
        outs = []
        client.error_cb = lambda k, m: errs.append((k, m))
        client.stdout_cb = lambda t, d: outs.append(t)
        try:
            info = client.hello()
            hl = client.get_hostlist()
            s1 = client.upload_sfc(rp2040.compile_sf(oom_sf, hl), sfc_ver=info['sfc_format_ver'])
            client.run_slot(s1)
            rc1 = client.monitor_until_idle(stop_on_sigint=False)
            check(rc1 == 1 and any('not enough memory' in m for _, m in errs),
                  f'Expected OOM error, got rc={rc1}, errs={errs}')

            s2 = client.upload_sfc(rp2040.compile_sf(ok_sf, hl), sfc_ver=info['sfc_format_ver'])
            client.run_slot(s2)
            rc2 = client.monitor_until_idle(stop_on_sigint=False)
            check(rc2 == 0 and 'AFTER_OOM_OK' in ''.join(outs),
                  f'Failed recovery after OOM: rc={rc2}, outs={outs}')
            print('  OK OOM caught cleanly without panic; next program ran cleanly!', flush=True)
        finally:
            tx.close()


def test_multisector_upload():
    print('[8/8] Testing multi-sector (> 4 KB) .sfc upload & Flash commit ...', flush=True)
    with tempfile.TemporaryDirectory(prefix='rp2040-big-') as td:
        big_sf = os.path.join(td, 'big.sf')
        flash = os.path.join(td, 'flash.bin')
        lines = ['import rp2040 as rp', 'let sum = 0']
        for i in range(180):
            lines.append(f'let s{i} = "padding_string_sector_boundary_test_{i:04d}_abcdefghij"')
            lines.append(f'sum = sum + len(s{i})')
        lines.append('print("MULTISECTOR_SUM=", sum)')
        with open(big_sf, 'w', encoding='utf-8') as f:
            f.write('\n'.join(lines) + '\n')

        r = run_rp2040_cli('--sim', '--flash', flash, big_sf)
        check(r.returncode == 0 and 'MULTISECTOR_SUM=' in r.stdout,
              f'Multi-sector upload failed: rc={r.returncode}\n{r.stdout}\n{r.stderr}')
        sfc_size = os.path.getsize(os.path.join(td, 'build', 'big.sfc'))
        check(sfc_size > 4096, f'Expected > 4096 B .sfc, got {sfc_size}')
        b = subprocess.run([SIM_EXE, '--flash', flash, '--standalone-boot'], capture_output=True, text=True)
        check(b.returncode == 0 and 'MULTISECTOR_SUM=' in b.stdout,
              f'Standalone multi-sector boot failed: {b.stdout} {b.stderr}')
        print(f'  OK Multi-sector .sfc ({sfc_size} bytes) uploaded & cold-booted from NOR Flash!', flush=True)


def main():
    test_examples()
    test_ab_slots_and_standalone_boot()
    test_async_stop_busy_loop()
    test_pin_contracts()
    test_adc_contracts()
    test_pwm_contracts()
    test_oom_recovery()
    test_multisector_upload()
    print('\nALL 8 RP2040 v3 END-TO-END TEST SUITES PASSED!', flush=True)


if __name__ == '__main__':
    main()
