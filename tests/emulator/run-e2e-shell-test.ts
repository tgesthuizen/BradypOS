/*
 * Host-side end-to-end shell test for the DEFAULT BradypOS distribution
 * (dist/default.yaml: kernel + root + shterm + bsh + pl011, init entries
 * bsh + pl011).
 *
 * Purpose: catch the PL011 UARTIFLS/RTIM sporadic-input bug (fixed on
 * main by commit adec5e135) and the bsh missing-echo bug (fixed by
 * commit d5e829c60) in one emulator run, driven entirely from the host.
 * A guest test binary must NOT be used here: with bsh running, bsh is
 * the term-service consumer and a guest binary would compete with it
 * for fed bytes (the same reason itest_irq/itest_shell are kept out of
 * tests/dist/itest.yaml).
 *
 * The test boots the default image in rp2040js and then:
 *
 *   1. Waits for the bsh prompt on UART0 TX. The prompt is detected as
 *      the line-anchored byte sequence "\n> " (0x0a 0x3e 0x20): the
 *      boot motd ASCII art (dist/motd.txt) contains "> " mid-line, so
 *      an unanchored search would false-positive. This assumes no motd
 *      line ever starts with "> " and that /etc/version ends with a
 *      newline (both true for the shipped files).
 *   2. Register check (host-side bus reads against the emulator):
 *        - UARTIFLS (0x40034034): the fixed pl011 driver writes 0x00
 *          (both trigger selects at the minimum). The check requires
 *          the whole 6-bit field to be 0, which holds for the fixed
 *          driver and fails for the reset default 0x12 (half-full RX
 *          trigger) -- and also fails on a stock rp2040js, where the
 *          unimplemented register reads as 0xffffffff.
 *        - UARTIMSC (0x40034038): RXIM (bit 4) and RTIM (bit 6) must
 *          both be unmasked.
 *   3. End-to-end echo: feeds one byte (0x41, 'A') into UART0 RX via
 *      mcu.uart[0].feedByte() and waits for the echoed byte on UART0
 *      TX. With the UARTIFLS/RTIM bug present AND the emulator patch
 *      applied, one byte does not reach the half-full RX trigger (8
 *      bytes) and RTIM is masked, so the byte sits in the FIFO, bsh
 *      never receives it and no echo appears -> FAIL. With the fix
 *      (UARTIFLS=0 -> trigger 2 bytes, RTIM unmasked), the single byte
 *      still does not fire RIM (1 < 2) but the receive-timeout
 *      interrupt fires after 32 bit periods, the driver drains the
 *      FIFO, bsh reads the byte and echoes it -> PASS. This case also
 *      catches the bsh echo bug (d5e829c60): without the readline()
 *      echo the byte is received but never written back -> FAIL.
 *   4. Command round trip: feeds '\r' and waits for bsh to execute the
 *      (invalid) command line "A" and print "Invalid command",
 *      proving the full input -> line buffer -> parse -> output path.
 *
 * Results are reported with the integration-test line protocol (see
 * tests/framework/itest.h), emitted by the runner itself since no guest
 * suite exists in this image:
 *
 *   ITEST-CASES <suite> <case> [<case> ...]
 *   TEST <suite>.<case> PASS|FAIL [<detail>]
 *   ITEST-DONE <suite> <passed> <failed>
 *
 * Suites: itest_hwconfig (uartifls, uartimsc_rxim, uartimsc_rtim) and
 * itest_bsh_echo (prompt_seen, echo_single_byte, command_roundtrip).
 *
 * Exit codes (same contract as run-integration-tests.ts):
 *   exit 0  all cases passed           (prints "ALL TESTS PASSED")
 *   exit 1  any case failed            (prints "TESTS FAILED")
 *   exit 2  timeout / deadlock / boot failure
 *   exit 3  emulator fault (breakpoint loop)
 *
 * Every exit path prints a final verdict line:
 *   DISTRIBUTION RESULT: PASS (...) / DISTRIBUTION RESULT: FAIL (...)
 *
 * REQUIREMENT: the emulator must model UARTIFLS/RTIM, i.e. run against
 * an rp2040js checkout with tests/emulator/rp2040js-uart-ifls-rtim.patch
 * applied (see tests/README.md). On a stock emulator the uartifls
 * register check FAILs with "emulator does not model UARTIFLS" and the
 * echo case passes vacuously (stock feedByte() sets the RX interrupt
 * unconditionally), so the run still goes red -- but apply the patch
 * for the echo case to be meaningful.
 *
 * Usage:
 *   tsx run-e2e-shell-test.ts --image <file.hex> [--timeout-ms <ms>]
 *       [--max-instructions <n>] [--boot-timeout-ms <ms>]
 *       [--stage-timeout-ms <ms>] [--stall-grace-ms <ms>]
 *
 * Environment:
 *   RP2040JS_HOME  location of the rp2040js checkout
 *                  (default: /workdir/rp2040js-1.4.4, the path inside
 *                  the rp2040js-emulator docker image)
 */

const RP2040JS_HOME = process.env.RP2040JS_HOME ?? '/workdir/rp2040js-1.4.4';

const { RP2040 } = await import(`${RP2040JS_HOME}/src/rp2040.js`);
const { SimulationClock } = await import(
  `${RP2040JS_HOME}/src/clock/simulation-clock.js`
);
const { bootromB1 } = await import(`${RP2040JS_HOME}/demo/bootrom.js`);
const fs = await import('fs');

/* ------------------------------------------------------------------ */
/* Arguments                                                           */
/* ------------------------------------------------------------------ */

interface RunnerArgs {
  image: string;
  timeoutMs: number;
  maxInstructions: number;
  bootTimeoutMs: number;
  stageTimeoutMs: number;
  stallGraceMs: number;
}

function parseArgs(argv: string[]): RunnerArgs {
  const args: RunnerArgs = {
    image: '',
    timeoutMs: 180000,
    maxInstructions: 500000000,
    bootTimeoutMs: 60000,
    stageTimeoutMs: 30000,
    stallGraceMs: 5000,
  };
  for (let i = 0; i < argv.length; i++) {
    const arg = argv[i];
    const next = () => argv[++i];
    switch (arg) {
      case '--image':
        args.image = next();
        break;
      case '--timeout-ms':
        args.timeoutMs = parseInt(next(), 10);
        break;
      case '--max-instructions':
        args.maxInstructions = parseInt(next(), 10);
        break;
      case '--boot-timeout-ms':
        args.bootTimeoutMs = parseInt(next(), 10);
        break;
      case '--stage-timeout-ms':
        args.stageTimeoutMs = parseInt(next(), 10);
        break;
      case '--stall-grace-ms':
        args.stallGraceMs = parseInt(next(), 10);
        break;
      default:
        console.error(`unknown argument: ${arg}`);
        process.exit(2);
    }
  }
  if (!args.image) {
    console.error(
      'usage: run-e2e-shell-test.ts --image <file.hex> [--timeout-ms <ms>] [--max-instructions <n>] [--boot-timeout-ms <ms>] [--stage-timeout-ms <ms>] [--stall-grace-ms <ms>]',
    );
    process.exit(2);
  }
  return args;
}

const args = parseArgs(process.argv.slice(2));

if (!fs.existsSync(args.image)) {
  console.error(`TESTS FAILED: image ${args.image} not found`);
  console.error('DISTRIBUTION RESULT: FAIL (image file not found)');
  process.exit(2);
}

console.log(
  `[runner] image=${args.image} mode=shell-e2e timeout=${args.timeoutMs}ms boot-timeout=${args.bootTimeoutMs}ms stage-timeout=${args.stageTimeoutMs}ms`,
);

/* ------------------------------------------------------------------ */
/* Test protocol state                                                 */
/* ------------------------------------------------------------------ */

const SUITES: { [suite: string]: string[] } = {
  itest_hwconfig: ['uartifls', 'uartimsc_rxim', 'uartimsc_rtim'],
  itest_bsh_echo: ['prompt_seen', 'echo_single_byte', 'command_roundtrip'],
};

interface CaseResult {
  verdict: 'PASS' | 'FAIL';
  detail?: string;
}

const results = new Map<string, CaseResult>();

function emitTest(
  suite: string,
  testCase: string,
  verdict: 'PASS' | 'FAIL',
  detail?: string,
): void {
  results.set(`${suite}.${testCase}`, { verdict, detail });
  console.log(
    `TEST ${suite}.${testCase} ${verdict}${detail !== undefined ? ` ${detail}` : ''}`,
  );
}

function emitDone(suite: string): void {
  let passed = 0;
  let failed = 0;
  for (const c of SUITES[suite]) {
    const r = results.get(`${suite}.${c}`);
    if (r?.verdict === 'PASS') passed++;
    else failed++;
  }
  console.log(`ITEST-DONE ${suite} ${passed} ${failed}`);
}

for (const [suite, cases] of Object.entries(SUITES)) {
  console.log(`ITEST-CASES ${suite} ${cases.join(' ')}`);
}

function countPassedCases(): number {
  return [...results.values()].filter((r) => r.verdict === 'PASS').length;
}

/** Final verdict line + exit, implementing the distribution contract. */
function verdict(code: number, reason: string): never {
  if (code === 0) {
    console.log(
      `DISTRIBUTION RESULT: PASS (all ${Object.keys(SUITES).length} suites reported, ${countPassedCases()} cases passed)`,
    );
  } else {
    console.error(`DISTRIBUTION RESULT: FAIL (${reason})`);
  }
  process.exit(code);
}

/** All cases reported: evaluate and exit 0/1. */
function finish(): never {
  const failed = [...results.entries()].filter(([, r]) => r.verdict === 'FAIL');
  if (failed.length === 0) {
    console.log('ALL TESTS PASSED');
    verdict(0, '');
  }
  console.log('TESTS FAILED');
  for (const [key, r] of failed) {
    console.error(`  unexpected failure: ${key}${r.detail ? `: ${r.detail}` : ''}`);
  }
  verdict(1, 'case failures (see above)');
}

/* ------------------------------------------------------------------ */
/* Scenario constants                                                  */
/* ------------------------------------------------------------------ */

const UART0_BASE = 0x40034000;
const UARTIFLS_ADDR = UART0_BASE + 0x034;
const UARTIMSC_ADDR = UART0_BASE + 0x038;
const UARTIMSC_RXIM = 1 << 4;
const UARTIMSC_RTIM = 1 << 6;

/** Line-anchored bsh prompt: "\n> " (see the header comment). */
const PROMPT_BYTES = [0x0a, 0x3e, 0x20];
/** Byte fed for the echo test: 'A'. */
const ECHO_BYTE = 0x41;
/** Byte fed to complete the command line: '\r'. */
const COMMAND_BYTE = 0x0d;
/** What bsh prints when executing the invalid command line "A". */
const COMMAND_RESPONSE = 'Invalid command';

function stringBytes(s: string): number[] {
  return [...s].map((c) => c.charCodeAt(0));
}

/* ------------------------------------------------------------------ */
/* Emulator setup                                                      */
/* ------------------------------------------------------------------ */

/** Minimal Intel HEX loader (data records and extended linear address
 * records), matching what arm-none-eabi-objcopy -O ihex produces. */
function loadHex(source: string, target: Uint8Array, baseAddress: number) {
  let highAddressBytes = 0;
  for (const line of source.split('\n')) {
    if (line.length < 11 || line[0] !== ':') continue;
    const type = line.substr(7, 2);
    if (type === '04') {
      highAddressBytes = parseInt(line.substr(9, 4), 16);
    } else if (type === '00') {
      const bytes = parseInt(line.substr(1, 2), 16);
      const addr =
        ((highAddressBytes << 16) | parseInt(line.substr(3, 4), 16)) -
        baseAddress;
      for (let i = 0; i < bytes; i++) {
        target[addr + i] = parseInt(line.substr(9 + i * 2, 2), 16);
      }
    }
  }
}

const clock = new SimulationClock();
const mcu = new RP2040(clock);

// Load the bootrom first: reset() fills flash with 0xff and picks up the
// initial SP from the bootrom vector table.
mcu.loadBootrom(bootromB1);
loadHex(fs.readFileSync(args.image, 'utf-8'), mcu.flash, 0x10000000);

/** All bytes observed on UART0 TX so far (also echoed to stdout). */
const txBytes: number[] = [];

mcu.uart[0].onByte = (value: number) => {
  process.stdout.write(new Uint8Array([value]));
  txBytes.push(value);
};

/** True when `pattern` occurs in txBytes at index >= fromIndex. */
function txContainsFrom(fromIndex: number, pattern: number[]): boolean {
  outer: for (let i = fromIndex; i + pattern.length <= txBytes.length; i++) {
    for (let j = 0; j < pattern.length; j++) {
      if (txBytes[i + j] !== pattern[j]) continue outer;
    }
    return true;
  }
  return false;
}

// The kernel is built with BRADYPOS_KERN_SEMIHOSTING=OFF, so no semihosting
// calls are expected. Any breakpoint most likely indicates a crash
// (unhandled exception vectors trap with bkpt #0); log them and bail out
// if they repeat.
let breakCount = 0;
mcu.onBreak = (code: number) => {
  breakCount++;
  console.error(
    `[emulator] bkpt code=0x${code.toString(16)} pc=0x${mcu.core.PC.toString(16)}`,
  );
  if (breakCount > 50) {
    console.error('TESTS FAILED: too many breakpoints (crash loop?)');
    verdict(3, 'emulator breakpoint loop (crash?)');
  }
};

mcu.core.PC = 0x10000000;

/* ------------------------------------------------------------------ */
/* Register checks (host-side bus reads)                               */
/* ------------------------------------------------------------------ */

function hex32(v: number): string {
  return `0x${(v >>> 0).toString(16).padStart(8, '0')}`;
}

function runRegisterChecks(): void {
  const ifls = mcu.readUint32(UARTIFLS_ADDR) >>> 0;
  const imsc = mcu.readUint32(UARTIMSC_ADDR) >>> 0;

  // UARTIFLS: the fixed pl011 driver (commit adec5e135) writes 0x00,
  // putting both trigger selects at the minimum. The reset default is
  // 0x12 (both selects at half-full). Check the whole 6-bit field: it
  // is 0 exactly when the driver wrote 0x00, and non-zero for the
  // reset default -- regardless of which of the two fields is RX vs TX.
  if ((ifls & 0x3f) === 0) {
    emitTest(
      'itest_hwconfig',
      'uartifls',
      'PASS',
      `UARTIFLS=${hex32(ifls)} (FIFO trigger selects at minimum)`,
    );
  } else if (ifls === 0xffffffff) {
    emitTest(
      'itest_hwconfig',
      'uartifls',
      'FAIL',
      'UARTIFLS read 0xffffffff: the emulator does not model UARTIFLS (apply tests/emulator/rp2040js-uart-ifls-rtim.patch)',
    );
  } else {
    emitTest(
      'itest_hwconfig',
      'uartifls',
      'FAIL',
      `UARTIFLS=${hex32(ifls)}: trigger select fields not 0 (reset default 0x12 = half-full RX trigger, 8 bytes; the pl011 fix adec5e135 writes 0x00)`,
    );
  }

  if ((imsc & UARTIMSC_RXIM) !== 0) {
    emitTest(
      'itest_hwconfig',
      'uartimsc_rxim',
      'PASS',
      `UARTIMSC=${hex32(imsc)}: RXIM (bit 4) unmasked`,
    );
  } else {
    emitTest(
      'itest_hwconfig',
      'uartimsc_rxim',
      'FAIL',
      `UARTIMSC=${hex32(imsc)}: RXIM (bit 4) masked -- RX FIFO level interrupt never fires`,
    );
  }

  if ((imsc & UARTIMSC_RTIM) !== 0) {
    emitTest(
      'itest_hwconfig',
      'uartimsc_rtim',
      'PASS',
      `UARTIMSC=${hex32(imsc)}: RTIM (bit 6) unmasked`,
    );
  } else {
    emitTest(
      'itest_hwconfig',
      'uartimsc_rtim',
      'FAIL',
      `UARTIMSC=${hex32(imsc)}: RTIM (bit 6) masked -- receive timeout interrupt never fires (pl011 fix adec5e135 unmasks it)`,
    );
  }

  emitDone('itest_hwconfig');
}

/* ------------------------------------------------------------------ */
/* Scenario state machine                                              */
/* ------------------------------------------------------------------ */

type Stage = 'boot' | 'echo' | 'command' | 'done';

const cycleNanos = 1e9 / 125_000_000;
const startWall = Date.now();
let executed = 0;
let stage: Stage = 'boot';
let stageDeadline = startWall + args.bootTimeoutMs;
let txMark = 0;
let stallSince: number | null = null;

/** Fail the cases that a stage was supposed to produce, then exit. */
function failStage(reason: string, exitCode: number, verdictReason: string): never {
  if (stage === 'boot') {
    emitTest('itest_bsh_echo', 'prompt_seen', 'FAIL', reason);
    emitTest('itest_bsh_echo', 'echo_single_byte', 'FAIL', 'not reached: no shell prompt');
    emitTest('itest_bsh_echo', 'command_roundtrip', 'FAIL', 'not reached: no shell prompt');
    emitDone('itest_bsh_echo');
    for (const c of SUITES.itest_hwconfig) {
      emitTest('itest_hwconfig', c, 'FAIL', 'not reached: no shell prompt');
    }
    emitDone('itest_hwconfig');
  } else if (stage === 'echo') {
    emitTest('itest_bsh_echo', 'echo_single_byte', 'FAIL', reason);
    emitTest('itest_bsh_echo', 'command_roundtrip', 'FAIL', 'skipped: echo_single_byte failed');
    emitDone('itest_bsh_echo');
  } else {
    emitTest('itest_bsh_echo', 'command_roundtrip', 'FAIL', reason);
    emitDone('itest_bsh_echo');
  }
  console.log('TESTS FAILED');
  verdict(exitCode, verdictReason);
}

function onStageTimeout(): never {
  const now = Date.now();
  if (stage === 'boot') {
    failStage(
      `bsh prompt "> " never appeared on UART0 TX within ${args.bootTimeoutMs}ms (boot failure?)`,
      2,
      `timeout waiting for the bsh prompt after ${now - startWall}ms wall clock`,
    );
  } else if (stage === 'echo') {
    failStage(
      `fed byte 0x${ECHO_BYTE.toString(16)} ('A') never echoed on UART0 TX within ${args.stageTimeoutMs}ms: the byte is stuck in the UART RX FIFO (UARTIFLS RX trigger not reached and/or RTIM masked -- pl011 fix adec5e135?) or bsh does not echo (bsh fix d5e829c60?)`,
      1,
      'case failures (see above)',
    );
  } else {
    failStage(
      `"${COMMAND_RESPONSE}" never appeared on UART0 TX within ${args.stageTimeoutMs}ms after feeding '\\r'`,
      1,
      'case failures (see above)',
    );
  }
}

function onStall(): never {
  if (stage === 'boot') {
    failStage(
      'CPU waiting (WFI) with no pending alarm during boot -- deadlock',
      2,
      'deadlock during boot (CPU waiting with no pending alarm)',
    );
  } else if (stage === 'echo') {
    failStage(
      `CPU idle in WFI with no pending interrupts/alarms after the 0x${ECHO_BYTE.toString(16)} feed: the byte is stuck in the UART RX FIFO (UARTIFLS RX trigger not reached and RTIM masked -- pl011 fix adec5e135?)`,
      1,
      'case failures (see above)',
    );
  } else {
    failStage(
      `CPU idle in WFI with no pending interrupts/alarms while waiting for "${COMMAND_RESPONSE}"`,
      1,
      'case failures (see above)',
    );
  }
}

/* ------------------------------------------------------------------ */
/* Main loop                                                           */
/* ------------------------------------------------------------------ */

while (true) {
  const now = Date.now();

  // --- Stage observations and transitions (host actions happen here,
  // --- between emulated instructions, never inside a clock callback) ---
  if (stage === 'boot' && txContainsFrom(0, PROMPT_BYTES)) {
    emitTest('itest_bsh_echo', 'prompt_seen', 'PASS', 'bsh prompt "> " observed on UART0 TX');
    runRegisterChecks();
    // Feed one byte into UART0 RX, simulating a keystroke. With the
    // UARTIFLS/RTIM fix this does not reach the RX trigger level
    // (1 < 2 bytes) and is delivered via the receive-timeout interrupt.
    txMark = txBytes.length;
    mcu.uart[0].feedByte(ECHO_BYTE);
    stage = 'echo';
    stageDeadline = now + args.stageTimeoutMs;
    stallSince = null;
  } else if (stage === 'echo' && txContainsFrom(txMark, [ECHO_BYTE])) {
    emitTest(
      'itest_bsh_echo',
      'echo_single_byte',
      'PASS',
      `fed 0x${ECHO_BYTE.toString(16)} ('A') was echoed back on UART0 TX`,
    );
    // Complete the command line: bsh executes "A" and prints
    // "Invalid command".
    txMark = txBytes.length;
    mcu.uart[0].feedByte(COMMAND_BYTE);
    stage = 'command';
    stageDeadline = now + args.stageTimeoutMs;
    stallSince = null;
  } else if (
    stage === 'command' &&
    txContainsFrom(txMark, stringBytes(COMMAND_RESPONSE))
  ) {
    emitTest(
      'itest_bsh_echo',
      'command_roundtrip',
      'PASS',
      `bsh executed the fed command line and printed "${COMMAND_RESPONSE}"`,
    );
    emitDone('itest_bsh_echo');
    stage = 'done';
    finish();
  }

  // --- Deadlines ---
  if (now - startWall > args.timeoutMs) {
    console.error(`TESTS FAILED: timeout after ${now - startWall} ms wall clock`);
    failStage(`global timeout after ${args.timeoutMs}ms wall clock`, 2, `timeout after ${now - startWall} ms wall clock`);
  }
  if (executed >= args.maxInstructions) {
    console.error(`TESTS FAILED: instruction budget of ${args.maxInstructions} exhausted`);
    failStage(`instruction budget of ${args.maxInstructions} exhausted`, 2, `instruction budget of ${args.maxInstructions} exhausted (hang or idle wedge)`);
  }
  if (now > stageDeadline) {
    onStageTimeout();
  }

  // --- Execute one instruction, or fast-forward virtual time while the
  // --- CPU is waiting for an interrupt (WFI) ---
  if (mcu.core.waiting) {
    const { nanosToNextAlarm } = clock;
    if (nanosToNextAlarm <= 0 || !isFinite(nanosToNextAlarm)) {
      // No future wakeup source exists. Nothing can change until the
      // host acts; all host actions for the current stage have already
      // been performed, so this is a stall. Allow a short wall-clock
      // grace period before declaring it (paranoia against transient
      // idle states early in boot).
      if (stallSince === null) stallSince = now;
      if (now - stallSince > args.stallGraceMs) {
        onStall();
      }
      continue;
    }
    stallSince = null;
    clock.tick(nanosToNextAlarm);
    executed += Math.floor(nanosToNextAlarm / cycleNanos);
    /* The fast-forward above fires the alarms that fall due (e.g. the
     * systick alarm or the UART receive-timeout alarm), which pend
     * interrupts in the core. Real hardware services a pended interrupt
     * when it wakes from WFI; rp2040js only checks for pended interrupts
     * inside executeInstruction(), which the waiting branch never calls
     * -- without this the CPU would sleep through its own interrupts
     * forever and virtual time would freeze. Execute one instruction so
     * the core takes the pended exception and wakes up, like real
     * hardware. */
    if (mcu.core.interruptsUpdated) {
      mcu.core.executeInstruction();
      executed++;
    }
  } else {
    stallSince = null;
    const cycles = mcu.core.executeInstruction();
    clock.tick(cycles * cycleNanos);
    executed++;
  }
  if (executed % 100000000 === 0) {
    console.error(
      `[runner] ${executed} instructions, pc=0x${mcu.core.PC.toString(16)}, stage=${stage}, ${((Date.now() - startWall) / 1000).toFixed(1)}s wall`,
    );
  }
}
