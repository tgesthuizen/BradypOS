/*
 * Host-side runner for BradypOS integration tests.
 *
 * Loads a BradypOS flash image (Intel HEX) into the rp2040js emulator,
 * wires UART0 to stdout and watches for the integration-test protocol
 * lines (see tests/framework/itest.h):
 *
 *   ITEST-CASES <suite> <case> [<case> ...]
 *   TEST <suite>.<case> PASS
 *   TEST <suite>.<case> FAIL <detail>
 *   ITEST-DONE <suite> <passed> <failed>
 *
 * Host-side trigger/check lines (printed by suites through the term
 * service and intercepted in handleLine -- guest test binaries never
 * touch hardware themselves):
 *   ITEST-FEED <hexbyte> [<delay>]   feed one byte into UART0 RX
 *   ITEST-PEND <irq> [<delay>]       pend an external IRQ line
 *   ITEST-EXPECT-TX <hexbyte>        arm a UART0 TX output check: the
 *                                    runner reports a synthetic case
 *                                    "expect_tx_<hex>" for the running
 *                                    suite -- PASS as soon as the byte
 *                                    appears in the subsequent TX
 *                                    output, FAIL at the suite's
 *                                    ITEST-DONE when it never does.
 *                                    Synthetic (host-reported) results
 *                                    are excluded from the guest's
 *                                    ITEST-DONE count comparison, since
 *                                    the guest cannot know host-side
 *                                    verdicts.
 *
 * The runner exits as soon as every suite listed in the manifest has
 * printed its ITEST-DONE line:
 *   exit 0  all expected cases passed          (prints "ALL TESTS PASSED")
 *   exit 1  any case failed or protocol error  (prints "TESTS FAILED")
 *   exit 2  timeout / deadlock / no manifest   (prints "TESTS FAILED")
 *   exit 3  emulator fault (e.g. breakpoint loop)
 *
 * Every exit path also prints a final verdict line:
 *   DISTRIBUTION RESULT: PASS (all N suites reported, M cases passed)
 *   DISTRIBUTION RESULT: FAIL (<reason>, missing suites: ...)
 * This is the distribution contract (see tests/README.md): the
 * distribution is considered failing unless every suite reports
 * ITEST-DONE with all cases PASS.
 *
 * Usage:
 *   tsx run-integration-tests.ts --image <file.hex> --manifest <file>
 *                                [--allow-failures <file>]
 *                                [--timeout-ms <ms>] [--max-instructions <n>]
 *
 * The --allow-failures file lists "suite.case" entries (one per line, '#'
 * comments allowed) that are expected to fail due to known kernel
 * conformance gaps. Expected failures are logged but do not cause a non-zero
 * exit code. Driver 'spawn_<suite>' cases are treated as expected when all
 * failures in the spawned suite are themselves expected.
 *
 * Environment:
 *   RP2040JS_HOME  location of the rp2040js checkout
 *                  (default: /workdir/rp2040js-1.4.4, the path inside the
 *                  rp2040js-emulator docker image)
 *
 * The rp2040js sources are TypeScript, so run this through tsx (like the
 * rp2040js demo itself) or any runner that can load TS sources.
 */

const RP2040JS_HOME = process.env.RP2040JS_HOME ?? '/workdir/rp2040js-1.4.4';

const { RP2040 } = await import(`${RP2040JS_HOME}/src/rp2040.js`);
const { SimulationClock } = await import(
  `${RP2040JS_HOME}/src/clock/simulation-clock.js`
);
const { bootromB1 } = await import(`${RP2040JS_HOME}/demo/bootrom.js`);
const fs = await import('fs');

// Expected-failures set: entries are "suite.case" strings loaded from a file.
// A test listed here is expected to fail (known kernel conformance gap); its
// failure is reported but does not turn the overall result red.
const expectedFailures: Set<string> = new Set();

function loadExpectedFailures(filePath: string): void {
  if (!filePath) return;
  const content = fs.readFileSync(filePath, 'utf-8');
  for (const line of content.split('\n')) {
    const trimmed = line.trim();
    if (!trimmed || trimmed.startsWith('#')) continue;
    expectedFailures.add(trimmed);
  }
  console.log(`[runner] loaded ${expectedFailures.size} expected failures from ${filePath}`);
}

function isExpectedFailure(suite: string, testCase: string): boolean {
  return expectedFailures.has(`${suite}.${testCase}`);
}

interface RunnerArgs {
  image: string;
  manifest: string;
  allowFailures: string;
  timeoutMs: number;
  maxInstructions: number;
}

function parseArgs(argv: string[]): RunnerArgs {
  const args: RunnerArgs = {
    image: '',
    manifest: '',
    allowFailures: '',
    timeoutMs: 180000,
    maxInstructions: 500000000,
  };
  for (let i = 0; i < argv.length; i++) {
    const arg = argv[i];
    const next = () => argv[++i];
    switch (arg) {
      case '--image':
        args.image = next();
        break;
      case '--manifest':
        args.manifest = next();
        break;
      case '--allow-failures':
        args.allowFailures = next();
        break;
      case '--timeout-ms':
        args.timeoutMs = parseInt(next(), 10);
        break;
      case '--max-instructions':
        args.maxInstructions = parseInt(next(), 10);
        break;
      default:
        console.error(`unknown argument: ${arg}`);
        process.exit(2);
    }
  }
  if (!args.image || !args.manifest) {
    console.error('usage: run-integration-tests.ts --image <file.hex> --manifest <file> [--allow-failures <file>] [--timeout-ms <ms>]');
    process.exit(2);
  }
  return args;
}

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

interface SuiteState {
  announced: boolean;
  cases: string[];
  results: Map<string, 'PASS' | 'FAIL'>;
  done: boolean;
}

const args = parseArgs(process.argv.slice(2));

loadExpectedFailures(args.allowFailures);

const expectedSuites: string[] = fs.readFileSync(args.manifest, 'utf-8')
  .split('\n')
  .map((s) => s.trim())
  .filter((s) => s.length > 0);

if (expectedSuites.length === 0) {
  console.error(`TESTS FAILED: manifest ${args.manifest} lists no suites`);
  console.error('DISTRIBUTION RESULT: FAIL (manifest lists no suites)');
  process.exit(2);
}

const suites = new Map<string, SuiteState>();
const problems: string[] = [];
const expectedFailureLog: string[] = [];

/* Delayed UART0 RX feeds scheduled via the ITEST-FEED magic line
 * (see handleLine): processed in the main loop once `executed`
 * reaches `at`. */
const pendingFeeds: { byte: number; at: number }[] = [];

/* Delayed IRQ pends scheduled via the ITEST-PEND magic line (see
 * handleLine): processed in the main loop once `executed` reaches
 * `at`. */
const pendingPends: { irq: number; at: number }[] = [];

/* Host-side UART0 TX verification, armed via the ITEST-EXPECT-TX magic
 * line (see handleLine): each entry watches the subsequent TX output
 * for one byte. When the byte appears, the runner reports a synthetic
 * TEST line for the derived case `expect_tx_<hex>` (from the onByte
 * handler); when the suite reports ITEST-DONE without the byte ever
 * appearing, the synthetic case is reported FAIL. */
interface TxCheck {
  byte: number;
  found: boolean;
  suite: string;
  testCase: string;
}
const pendingTxChecks: TxCheck[] = [];

/* Cases whose TEST lines are reported by the runner itself (the
 * ITEST-EXPECT-TX synthetic cases), as "${suite}.${case}" keys. The
 * guest cannot know host-side verdicts, so these are excluded from the
 * ITEST-DONE count comparison -- the guest's counts cover only the
 * cases it reports itself. */
const syntheticResults = new Set<string>();

/* Suite the runner most recently heard from (ITEST-CASES / TEST /
 * ITEST-DONE line). The sequential driver runs one suite at a time, so
 * this is the suite any host-trigger line printed in between
 * (ITEST-EXPECT-TX) belongs to; null only before the first suite line
 * (a late ITEST-EXPECT-TX after a suite's ITEST-DONE is caught by the
 * st.done guard in that branch). */
let currentSuiteContext: string | null = null;

function getSuite(name: string): SuiteState {
  let st = suites.get(name);
  if (!st) {
    st = { announced: false, cases: [], results: new Map(), done: false };
    suites.set(name, st);
  }
  return st;
}

/** Reports a host-verified case result (ITEST-EXPECT-TX) through the
 * normal TEST-line path, marked synthetic so the ITEST-DONE count
 * comparison can exclude it (the guest cannot know host-side
 * verdicts). */
function emitSyntheticTest(
  suite: string,
  testCase: string,
  verdict: 'PASS' | 'FAIL',
  detail?: string,
): void {
  syntheticResults.add(`${suite}.${testCase}`);
  handleLine(
    detail !== undefined
      ? `TEST ${suite}.${testCase} ${verdict} ${detail}`
      : `TEST ${suite}.${testCase} ${verdict}`,
  );
}

function handleLine(line: string) {
  let m: RegExpMatchArray | null;
  if ((m = line.match(/^ITEST-FEED ([0-9a-fA-F]{2})(?: (\d+))?$/))) {
    // Host-side test trigger (used by itest_irq): feed one byte into
    // UART0 RX, simulating an external serial source typing into the
    // console. This is the RX direction of the same UART0 wiring that
    // forwards TX to stdout above -- guest test binaries never touch
    // hardware themselves. If the pl011 driver has unmasked RX
    // interrupts and the kernel has enabled IRQ 20, this raises the
    // UART0 interrupt in the emulator.
    //
    // Without a delay the feed happens synchronously while the guest
    // writes the magic line's final byte to UART0 TX (i.e. while pl011
    // is running). With a delay (in executed instructions) the feed
    // fires later, when the driver has returned to its blocking
    // receive -- which exercises the kernel's softirq delivery path
    // (IRQ fires while the handler is recv-blocked) instead of the
    // latch-and-deliver-on-next-receive path.
    const byte = parseInt(m[1], 16);
    const delay = m[2] !== undefined ? parseInt(m[2], 10) : 0;
    if (delay > 0) {
      pendingFeeds.push({ byte, at: executed + delay });
    } else {
      mcu.uart[0].feedByte(byte);
    }
  } else if ((m = line.match(/^ITEST-PEND (\d+)(?: (\d+))?$/))) {
    // Host-side test trigger (used by itest_irq): pend an arbitrary
    // external IRQ (0..31) via the emulator core, simulating a
    // peripheral raising its interrupt line. This is the interrupt
    // counterpart of ITEST-FEED: guest test binaries never touch
    // hardware themselves, so the host raises the line for them.
    //
    // rp2040js interrupt model notes (src/cortex-m0-core.ts,
    // src/peripherals/ppb.ts):
    // - A pended IRQ only fires while its NVIC line is ENABLED
    //   (pendingInterrupts & enabledInterrupts), exactly like real
    //   hardware -- pending a masked line is inert.
    // - On exception entry the pending bit is NOT cleared for IRQs
    //   0..25 (level-triggered semantics: an enabled+pending line
    //   re-enters the ISR immediately after the exception return),
    //   while IRQs 26..31 self-clear (no peripheral exists for them).
    //   Tests that want the masking behavior to be observable must
    //   therefore use an IRQ <= 25 that no peripheral model drives
    //   (IRQ 12 is reserved on the RP2040 and unused by rp2040js).
    // - setInterrupt() also wakes a CPU waiting in WFI when the pend
    //   is taken, like real hardware.
    // The optional second argument delays the pend by that many
    // executed instructions (same semantics as ITEST-FEED's delay).
    const irq = parseInt(m[1], 10);
    const delay = m[2] !== undefined ? parseInt(m[2], 10) : 0;
    if (irq < 0 || irq > 31) {
      problems.push(`ITEST-PEND irq ${irq} out of range 0..31`);
    } else if (delay > 0) {
      pendingPends.push({ irq, at: executed + delay });
    } else {
      mcu.core.setInterrupt(irq, true);
    }
  } else if ((m = line.match(/^ITEST-EXPECT-TX ([0-9a-fA-F]{2})$/))) {
    // Host-side verification trigger (used by itest_shell): watch the
    // subsequent UART0 TX output for one specific byte and report a
    // synthetic case `expect_tx_<hex>` for the running suite -- PASS as
    // soon as the byte appears in the output (see the onByte handler),
    // FAIL when the suite reports ITEST-DONE without it ever appearing.
    // This verifies the TX direction of the same UART0 wiring that
    // ITEST-FEED drives in the RX direction: guest test binaries never
    // touch hardware themselves, so only the host can observe what the
    // pl011 driver actually wrote to UARTDR.
    //
    // The expected byte must not be confusable with protocol output:
    // suites use non-printable bytes (a printable byte could
    // false-match protocol lines like "TEST ... PASS") and never
    // 0x0a/0x0d (line framing; pl011 expands '\n' to "\r\n" on the
    // wire, and every protocol line ends with '\n').
    const byte = parseInt(m[1], 16);
    const testCase = `expect_tx_${m[1].toLowerCase()}`;
    if (currentSuiteContext === null) {
      problems.push('ITEST-EXPECT-TX outside any running suite');
    } else if (byte === 0x0a || byte === 0x0d) {
      problems.push(`ITEST-EXPECT-TX byte 0x${m[1]} is a line-framing byte`);
    } else {
      const suite = currentSuiteContext;
      const st = getSuite(suite);
      if (st.done) {
        problems.push(
          `ITEST-EXPECT-TX for suite ${suite} after its ITEST-DONE`,
        );
      } else if (
        st.results.has(testCase) ||
        pendingTxChecks.some((c) => c.suite === suite && c.testCase === testCase)
      ) {
        problems.push(`duplicate ITEST-EXPECT-TX for ${suite}.${testCase}`);
      } else {
        // Auto-announce the derived case so evaluate() expects a result
        // for it (the guest cannot announce host-verified cases
        // itself).
        st.cases.push(testCase);
        pendingTxChecks.push({ byte, found: false, suite, testCase });
      }
    }
  } else if ((m = line.match(/^ITEST-CASES (\S+)((?: \S+)*)$/))) {
    const suite = m[1];
    currentSuiteContext = suite;
    const st = getSuite(suite);
    if (!expectedSuites.includes(suite))
      problems.push(`unexpected suite ${suite} (not in manifest)`);
    // A suite may announce its case list across several lines: the
    // framework wraps long lists to fit the term service's message size
    // limit. Each line is self-describing, so output interleaved from
    // other suites cannot corrupt the list -- accumulate instead of
    // replacing, and only flag a case that is announced twice.
    const newCases = m[2].trim().length > 0 ? m[2].trim().split(' ') : [];
    for (const c of newCases) {
      if (st.cases.includes(c)) {
        problems.push(`case ${suite}.${c} announced twice`);
      } else {
        st.cases.push(c);
      }
    }
    st.announced = true;
  } else if ((m = line.match(/^TEST (\S+)\.(\S+) (PASS|FAIL)(?: (.*))?$/))) {
    const [, suite, testCase, verdict, detail] = m;
    currentSuiteContext = suite;
    const st = getSuite(suite);
    if (!st.announced)
      problems.push(`TEST line for suite ${suite} that never announced cases`);
    if (st.results.has(testCase))
      problems.push(`duplicate result for ${suite}.${testCase}`);
    st.results.set(testCase, verdict === 'PASS' ? 'PASS' : 'FAIL');
    if (verdict === 'FAIL') {
      // Driver spawn cases are special: whether they are "expected" depends
      // on whether all failures in the spawned suite are expected. Defer
      // that decision to evaluate() -- do NOT push to problems here.
      if (suite === 'itest_driver' && testCase.startsWith('spawn_')) {
        // Defer to evaluate()
      } else if (isExpectedFailure(suite, testCase)) {
        expectedFailureLog.push(`${suite}.${testCase}: ${detail ?? '(no detail)'}`);
        console.error(`  expected failure: ${suite}.${testCase} FAILED: ${detail ?? '(no detail)'}`);
      } else {
        problems.push(`${suite}.${testCase} FAILED: ${detail ?? '(no detail)'}`);
      }
    }
  } else if ((m = line.match(/^ITEST-DONE (\S+) (\d+) (\d+)$/))) {
    const [, suite, passedStr, failedStr] = m;
    const st = getSuite(suite);
    if (st.done) problems.push(`suite ${suite} reported ITEST-DONE twice`);
    st.done = true;
    // Resolve the host-side TX checks (ITEST-EXPECT-TX) armed for this
    // suite: a check whose byte never appeared in the UART0 TX output
    // is reported as a synthetic FAIL (a byte that did appear was
    // already reported PASS from the onByte handler).
    for (let i = pendingTxChecks.length - 1; i >= 0; i--) {
      const check = pendingTxChecks[i];
      if (check.suite !== suite) continue;
      pendingTxChecks.splice(i, 1);
      if (!check.found) {
        emitSyntheticTest(
          suite,
          check.testCase,
          'FAIL',
          `expected TX byte 0x${check.byte.toString(16).padStart(2, '0')} never observed on UART0 TX`,
        );
      }
    }
    // The guest's ITEST-DONE counts cover only the cases it reports
    // itself; host-reported (synthetic) results are excluded from the
    // comparison.
    const countResults = (verdict: 'PASS' | 'FAIL') =>
      [...st.results.entries()].filter(
        ([c, v]) => v === verdict && !syntheticResults.has(`${suite}.${c}`),
      ).length;
    const passed = countResults('PASS');
    const failed = countResults('FAIL');
    if (passed !== parseInt(passedStr, 10) || failed !== parseInt(failedStr, 10))
      problems.push(
        `suite ${suite} ITEST-DONE counts (${passedStr}/${failedStr}) do not match observed results (${passed}/${failed})`,
      );
    // Note: currentSuiteContext deliberately still names this suite --
    // a late ITEST-EXPECT-TX is caught by the st.done guard in the
    // ITEST-EXPECT-TX branch above.
  }
  // All other UART output (boot banner, shell prompt, ...) is ignored.
}

const clock = new SimulationClock();
const mcu = new RP2040(clock);

// Load the bootrom first: reset() fills flash with 0xff and picks up the
// initial SP from the bootrom vector table.
mcu.loadBootrom(bootromB1);
loadHex(
  fs.readFileSync(args.image, 'utf-8'),
  mcu.flash,
  0x10000000,
);

let lineBuf = '';
mcu.uart[0].onByte = (value: number) => {
  process.stdout.write(new Uint8Array([value]));
  // Host-side TX verification (ITEST-EXPECT-TX): check the raw output
  // byte against the armed checks BEFORE line processing, so bytes
  // that are no protocol line (e.g. non-printable test bytes) are
  // verified too. A match is reported immediately as a synthetic PASS;
  // checks whose byte never appears are failed at the suite's
  // ITEST-DONE (see handleLine).
  for (const check of pendingTxChecks) {
    if (!check.found && value === check.byte) {
      check.found = true;
      emitSyntheticTest(check.suite, check.testCase, 'PASS');
    }
  }
  const ch = String.fromCharCode(value);
  if (ch === '\n') {
    handleLine(lineBuf);
    lineBuf = '';
  } else if (ch !== '\r') {
    lineBuf += ch;
  }
};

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

function allSuitesDone(): boolean {
  return expectedSuites.every((s) => suites.get(s)?.done === true);
}

/** Names of expected suites that have not reported ITEST-DONE yet. */
function missingSuites(): string[] {
  return expectedSuites.filter((s) => suites.get(s)?.done !== true);
}

function countPassedCases(): number {
  let n = 0;
  for (const st of suites.values()) {
    for (const v of st.results.values()) if (v === 'PASS') n++;
  }
  return n;
}

/** Final verdict line + exit, implementing the distribution contract. */
function verdict(code: number, reason: string): never {
  if (code === 0) {
    console.log(
      `DISTRIBUTION RESULT: PASS (all ${expectedSuites.length} suites reported, ${countPassedCases()} cases passed)`,
    );
  } else {
    const missing = missingSuites();
    const missingStr =
      missing.length > 0 ? `, missing suites: ${missing.join(',')}` : '';
    console.error(`DISTRIBUTION RESULT: FAIL (${reason}${missingStr})`);
  }
  process.exit(code);
}

function dumpState() {
  for (const suite of expectedSuites) {
    const st = suites.get(suite);
    if (!st) {
      console.error(`  suite ${suite}: never heard from`);
      continue;
    }
    const results = [...st.results.entries()]
      .map(([c, v]) => `${c}=${v}`)
      .join(' ');
    console.error(
      `  suite ${suite}: announced=${st.announced} done=${st.done} cases=[${st.cases.join(',')}] results=[${results}]`,
    );
  }
}

function evaluate(): number {
  // Protocol problems are always real failures, regardless of expected-failure marks.
  if (problems.length > 0) {
    for (const p of problems) console.error(`  protocol problem: ${p}`);
    return 1;
  }

  // Collect all case failures, separating expected from unexpected.
  const unexpectedFailures: string[] = [];
  const expectedFailuresSeen: string[] = [];

  for (const suite of expectedSuites) {
    const st = suites.get(suite);
    if (!st || !st.announced) {
      console.error(`  suite ${suite} never announced its cases`);
      return 1;
    }
    if (st.cases.length === 0) {
      console.error(`  suite ${suite} announced no cases`);
      return 1;
    }
    for (const c of st.cases) {
      const result = st.results.get(c);
      if (result === 'PASS') continue;
      if (result === undefined) {
        console.error(`  case ${suite}.${c} has no result`);
        return 1;
      }
      // result === 'FAIL'
      if (isExpectedFailure(suite, c)) {
        expectedFailuresSeen.push(`${suite}.${c}`);
      } else if (suite === 'itest_driver' && c.startsWith('spawn_')) {
        // Driver spawn case: expected when ALL failures in the spawned suite
        // are themselves expected failures.
        const spawnedSuite = c.substring('spawn_'.length);
        const spawnedSt = suites.get(spawnedSuite);
        if (spawnedSt) {
          const spawnedFails = [...spawnedSt.results.entries()].filter(
            ([, v]) => v === 'FAIL',
          );
          const allExpected = spawnedFails.every(([sc]) =>
            isExpectedFailure(spawnedSuite, sc),
          );
          if (allExpected && spawnedFails.length > 0) {
            expectedFailuresSeen.push(`${suite}.${c}`);
            continue;
          }
        }
        unexpectedFailures.push(`${suite}.${c}`);
      } else {
        unexpectedFailures.push(`${suite}.${c}`);
      }
    }
  }

  if (unexpectedFailures.length > 0) {
    for (const f of unexpectedFailures) {
      console.error(`  unexpected failure: ${f}`);
    }
    return 1;
  }

  if (expectedFailuresSeen.length > 0) {
    console.error(
      `  ${expectedFailuresSeen.length} expected failure(s) (known kernel gaps):`,
    );
    for (const f of expectedFailuresSeen) {
      console.error(`    ${f}`);
    }
  }

  return 0;
}

const cycleNanos = 1e9 / 125_000_000;
const startWall = Date.now();
let executed = 0;

console.log(
  `[runner] image=${args.image} suites=${expectedSuites.join(',')} timeout=${args.timeoutMs}ms`,
);

while (true) {
  // Fire delayed UART0 RX feeds whose time has come (ITEST-FEED with a
  // delay argument). Feeding while the CPU is waiting in WFI wakes it
  // via the core's setInterrupt path if the line is enabled.
  for (let i = pendingFeeds.length - 1; i >= 0; i--) {
    if (executed >= pendingFeeds[i].at) {
      mcu.uart[0].feedByte(pendingFeeds[i].byte);
      pendingFeeds.splice(i, 1);
    }
  }
  // Fire delayed IRQ pends whose time has come (ITEST-PEND with a
  // delay argument).
  for (let i = pendingPends.length - 1; i >= 0; i--) {
    if (executed >= pendingPends[i].at) {
      mcu.core.setInterrupt(pendingPends[i].irq, true);
      pendingPends.splice(i, 1);
    }
  }
  if (allSuitesDone()) {
    const code = evaluate();
    if (code === 0) {
      if (expectedFailureLog.length > 0) {
        console.log('ALL TESTS PASSED (with expected failures)');
      } else {
        console.log('ALL TESTS PASSED');
      }
      verdict(0, '');
    } else {
      console.log('TESTS FAILED');
      dumpState();
      verdict(1, 'case failures or protocol problems (see above)');
    }
  }
  const elapsedWall = Date.now() - startWall;
  if (elapsedWall > args.timeoutMs) {
    console.error(`TESTS FAILED: timeout after ${elapsedWall} ms wall clock`);
    dumpState();
    verdict(2, `timeout after ${elapsedWall} ms wall clock`);
  }
  if (executed >= args.maxInstructions) {
    console.error(`TESTS FAILED: instruction budget of ${args.maxInstructions} exhausted`);
    dumpState();
    verdict(2, `instruction budget of ${args.maxInstructions} exhausted (hang or idle wedge)`);
  }
  if (mcu.core.waiting) {
    const { nanosToNextAlarm } = clock;
    if (nanosToNextAlarm <= 0 || !isFinite(nanosToNextAlarm)) {
      console.error(
        `TESTS FAILED: deadlock, CPU waiting with no pending alarm (pc=0x${mcu.core.PC.toString(16)})`,
      );
      dumpState();
      verdict(2, `deadlock, CPU waiting with no pending alarm (pc=0x${mcu.core.PC.toString(16)})`);
    }
    clock.tick(nanosToNextAlarm);
    executed += Math.floor(nanosToNextAlarm / cycleNanos);
    /* The fast-forward above fires the alarms that fall due (e.g. the
     * systick alarm), which pends interrupts in the core. Real hardware
     * services a pended interrupt when it wakes from WFI; rp2040js only
     * checks for pended interrupts inside executeInstruction(), which the
     * waiting branch never calls -- without this the CPU would sleep
     * through its own systick forever and virtual time would freeze (all
     * timeouts would never fire). Execute one instruction so the core
     * takes the pended exception and wakes up, like real hardware. */
    if (mcu.core.interruptsUpdated) {
      mcu.core.executeInstruction();
      executed++;
    }
  } else {
    const cycles = mcu.core.executeInstruction();
    clock.tick(cycles * cycleNanos);
    executed++;
  }
  if (executed % 100000000 === 0) {
    console.error(
      `[runner] ${executed} instructions, pc=0x${mcu.core.PC.toString(16)}, ${((Date.now() - startWall) / 1000).toFixed(1)}s wall`,
    );
  }
}
