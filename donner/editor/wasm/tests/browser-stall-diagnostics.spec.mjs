import assert from "node:assert/strict";
import { mkdtemp, readdir, readFile, writeFile } from "node:fs/promises";
import { createRequire } from "node:module";
import { tmpdir } from "node:os";
import path from "node:path";
import test from "node:test";
import {
  browserProcessesUnder,
  classifyBrowserProcess,
  collectBrowserStallDiagnostics,
  commandFailure,
  describeCollectionFailure,
  extractCallGraph,
  formatStallSummary,
  kDeadlineToleranceMs,
  kEnableVariable,
  kLaunchProbeOnly,
  kMaxSampledProcesses,
  kMaxWindowSeconds,
  parseElapsedSeconds,
  parseProcessTable,
  recordBrowserStall,
  recordCloseStall,
  runBounded,
  selectSampledProcesses,
  shouldRecordBrowserStall,
  systemLogWindow,
} from "./browser-stall-diagnostics.mjs";

const { kStallGuardMs } = createRequire(import.meta.url)("./test-timing.cjs");

const kApp = "/private/home/runfiles/chrome-mac-arm64/Google Chrome for Testing.app/Contents";
const kHelper = `${kApp}/Frameworks/Google Chrome for Testing Framework.framework/Helpers`;
const kWorkerPid = 500;
// Shaped like `ps -A -ww -o pid=,ppid=,stat=,etime=,time=,rss=,args=` on macOS.
const kProcessTable = [
  `    1     0 Ss   02-03:04:05   1:02.03  12000 /sbin/launchd`,
  `  500   400 S          01:10   0:02.50  90000 node playwright worker`,
  `  610   500 Ss         01:05   0:00.90 150000 ${kApp}/MacOS/Google Chrome for Testing `
  + `--headless --user-data-dir=/private/home/profile --remote-debugging-pipe`,
  `  611   610 U          01:04   0:00.01  20000 ${kHelper}/Google Chrome for Testing Helper (GPU).app/`
  + `Contents/MacOS/Google Chrome for Testing Helper (GPU) --type=gpu-process --use-gl=angle`,
  `  612   610 S          01:04   0:00.20  40000 ${kHelper}/Google Chrome for Testing Helper.app/`
  + `Contents/MacOS/Google Chrome for Testing Helper --type=utility `
  + `--utility-sub-type=network.mojom.NetworkService`,
  `  613   610 S          01:03   0:00.30  60000 ${kHelper}/Google Chrome for Testing Helper `
  + `(Renderer).app/Contents/MacOS/Google Chrome for Testing Helper (Renderer) --type=renderer`,
  `  614   610 S          01:05   0:00.00   3000 ${kApp}/Frameworks/chrome_crashpad_handler --database=/x`,
  `  615   610 S          00:40   0:00.20  70000 ${kHelper}/Google Chrome for Testing Helper `
  + `(Renderer).app/Contents/MacOS/Google Chrome for Testing Helper (Renderer) --type=renderer`,
  `  700   500 R          00:00   0:00.00    900 /bin/ps -A -ww -o pid=,ppid=,stat=,etime=,time=,rss=,args=`,
  `  800     1 S          09:00   0:05.00 200000 ${kApp}/MacOS/Google Chrome for Testing --type=renderer`,
].join("\n");

const kSampleReport = [
  "Analysis of sampling Google Chrome for Testing Helper (GPU) (pid 611) every 1 millisecond",
  `Path:            ${kHelper}/Google Chrome for Testing Helper (GPU).app/Contents/MacOS/x`,
  "Hardware Model:  Mac00,0",
  "----",
  "",
  "Call graph:",
  "    812 Thread_1   DispatchQueue_1: com.apple.main-thread  (serial)",
  "      812 start  (in dyld) + 7184  [0x19489dd54]",
  "        812 mach_msg2_trap  (in libsystem_kernel.dylib) + 8  [0x194bfa3b4]",
  "",
  "Total number in stack (recursive counted multiple, when >=5):",
  "",
  "Sort by top of stack, same collapsed (when >= 5):",
  "        mach_msg2_trap  (in libsystem_kernel.dylib)        812",
  "",
  "Binary Images:",
  `       0x100000000 -        0x100001fff  +helper (0) <UUID> ${kHelper}/helper`,
].join("\n");

async function scratch(name) {
  return mkdtemp(path.join(process.env.TEST_TMPDIR ?? tmpdir(), `${name}-`));
}

test("process table rows keep app paths with spaces intact", () => {
  const rows = parseProcessTable(kProcessTable);
  assert.equal(rows.length, 10);
  assert.deepEqual(
    { ...rows[3], args: rows[3].args.slice(-26) },
    {
      pid: 611,
      ppid: 610,
      stat: "U",
      elapsed: "01:04",
      cpuTime: "0:00.01",
      rssKiB: 20000,
      args: "gpu-process --use-gl=angle",
    },
  );
  assert.deepEqual(parseProcessTable("garbage\n\n  x y z"), []);
});

test("elapsed times parse with optional hours and days", () => {
  assert.deepEqual(
    ["00:07", "01:05", "1:02:03", "02-03:04:05", "bad", "1:2:3:4"].map(parseElapsedSeconds),
    [7, 65, 3723, 183845, null, null],
  );
});

test("process roles come from fixed command-line switches only", () => {
  assert.deepEqual(
    [
      classifyBrowserProcess("x --type=gpu-process --foo", false),
      classifyBrowserProcess("x --type=renderer", false),
      classifyBrowserProcess(
        "x --type=utility --utility-sub-type=network.mojom.NetworkService",
        false,
      ),
      classifyBrowserProcess("x --type=utility --utility-sub-type=/private/path", false),
      classifyBrowserProcess("x/chrome_crashpad_handler --database=/x", false),
      classifyBrowserProcess("x --headless", true),
      classifyBrowserProcess("x --headless", false),
      classifyBrowserProcess("x/Playwright --inspector-pipe --headless", false, /--inspector-pipe/),
      classifyBrowserProcess("x --headless", true, /--inspector-pipe/),
    ],
    [
      "gpu-process",
      "renderer",
      "utility:network.mojom.NetworkService",
      "utility",
      "other",
      "browser",
      "other",
      "browser",
      "other",
    ],
  );
});

test("only the worker's descendants are reported, without command lines", () => {
  const processes = browserProcessesUnder(
    parseProcessTable(kProcessTable),
    kWorkerPid,
    new Set([700]),
  );
  assert.deepEqual(
    processes.map(({ kind, pid, stat }) => [kind, pid, stat]),
    [
      ["browser", 610, "Ss"],
      ["gpu-process", 611, "U"],
      ["utility:network.mojom.NetworkService", 612, "S"],
      ["renderer", 613, "S"],
      ["other", 614, "S"],
      ["renderer", 615, "S"],
    ],
  );
  assert.doesNotMatch(JSON.stringify(processes), /private|--/);
});

test("the browser, GPU and every renderer are sampled, within the limit", () => {
  const kinds = ["utility", "renderer", "other", "gpu-process", "browser", "renderer", "a", "b"];
  const selected = selectSampledProcesses(kinds.map((kind, pid) => ({ kind, pid })));
  assert.deepEqual(
    selected.map(({ kind, pid }) => `${kind}:${pid}`),
    ["browser:4", "gpu-process:3", "renderer:1", "renderer:5"],
  );
  const many = [
    "renderer",
    "renderer",
    "gpu-process",
    "renderer",
    "browser",
    "renderer",
    "renderer",
  ]
    .map((kind, pid) => ({ kind, pid }));
  assert.deepEqual(
    selectSampledProcesses(many).map(({ kind, pid }) => `${kind}:${pid}`),
    ["browser:4", "gpu-process:2", "renderer:0", "renderer:1", "renderer:3", "renderer:5"],
  );
  assert.equal(kMaxSampledProcesses, 6);
});

test("call graphs drop the report header and binary image paths", () => {
  const graph = extractCallGraph(kSampleReport);
  assert.equal(graph?.truncated, false);
  assert.match(graph?.text ?? "", /^Call graph:\n/);
  assert.match(graph?.text ?? "", /Sort by top of stack/);
  assert.doesNotMatch(graph?.text ?? "", /private|Hardware|Path:|Binary Images/);
  assert.equal(extractCallGraph("sample: unable to examine process"), null);

  const bounded = extractCallGraph(`Call graph:\n${"x".repeat(100)}\nBinary Images:\n`, 32);
  assert.deepEqual(
    [bounded?.truncated, Buffer.byteLength(bounded?.text ?? "")],
    [true, 32],
  );
  // "Call graph:\n" is 12 bytes; a 32-byte cut lands inside the seventh three-byte character.
  const wide = extractCallGraph(`Call graph:\n${"\u2500".repeat(30)}\n`, 32);
  assert.deepEqual([wide?.truncated, wide?.text], [true, `Call graph:\n${"\u2500".repeat(6)}`]);
});

test("failed commands are described without their command line", async () => {
  const directory = await scratch("stall-commands");
  const results = await Promise.all([
    // The stall guard bounds the commands that end on their own; only the second relies on its
    // bound firing.
    runBounded(process.execPath, ["-e", "process.exit(3)", directory], kStallGuardMs).done,
    runBounded(process.execPath, ["-e", "setTimeout(() => {}, 60000)", directory], 200).done,
    runBounded(path.join(directory, "missing-tool"), [directory], kStallGuardMs).done,
    runBounded(process.execPath, ["-e", "process.stdout.write('ok')"], kStallGuardMs).done,
  ]);
  assert.deepEqual(results, [
    { ok: false, stdout: "", error: "exit:3" },
    { ok: false, stdout: "", error: "timeout" },
    { ok: false, stdout: "", error: "error:ENOENT" },
    { ok: true, stdout: "ok", error: "" },
  ]);
});

test("the system log window covers browser launch and stays bounded", () => {
  const collected = Date.parse("2026-10-04T03:25:30.400Z");
  const finished = collected + 4_000;
  assert.equal(
    systemLogWindow(collected, finished, 30_000, 45),
    "2026-10-04T03:24:35Z 2026-10-04T03:25:35Z",
  );
  assert.equal(
    systemLogWindow(collected, finished, 30_000, null),
    "2026-10-04T03:24:50Z 2026-10-04T03:25:35Z",
  );
  const [start] = systemLogWindow(collected, finished, 10 * 3600_000, 99_999).split(" ");
  assert.equal(Math.round((collected - Date.parse(start)) / 1000), kMaxWindowSeconds);
});

test("collection writes a bounded, path-free record and removes raw reports", async () => {
  const outputDirectory = await scratch("stall-out");
  const scratchDirectory = await scratch("stall-raw");
  const calls = [];
  const run = (file, args) => {
    calls.push(path.basename(file));
    if (file === "/bin/ps") {
      return { pid: 700, done: Promise.resolve({ ok: true, stdout: kProcessTable, error: "" }) };
    }
    if (file === "/usr/sbin/sysctl") {
      return {
        pid: 701,
        done: Promise.resolve({ ok: true, stdout: "{ 2.50 2.10 1.90 }\n42\n", error: "" }),
      };
    }
    const pid = Number(args[0]);
    const rawPath = args[args.indexOf("-file") + 1];
    // Node's message for a failed command repeats its full command line, output path included.
    const refused = Object.assign(
      new Error(`Command failed: /usr/bin/sample ${args.join(" ")}\nsample: cannot examine`),
      { code: 1 },
    );
    const done = pid === 613
      ? Promise.resolve({ ok: false, stdout: "", error: commandFailure(refused) })
      : writeFile(rawPath, kSampleReport, "utf8").then(() => ({ ok: true, stdout: "", error: "" }));
    return { pid: 900 + pid, done };
  };
  let clock = Date.parse("2026-10-04T03:25:30.000Z");
  const summary = await collectBrowserStallDiagnostics({
    rootPid: kWorkerPid,
    outputDirectory,
    scratchDirectory,
    test: { title: "first browser command", status: "timedOut", durationMs: 30_000 },
    run,
    now: () => (clock += 2_000),
  });

  assert.deepEqual(calls.slice(0, 2), ["ps", "sysctl"]);
  assert.deepEqual(
    summary.samples.map(({ kind, file, error }) => [kind, file, error ?? null]),
    [
      ["browser", "sample-browser-610.txt", null],
      ["gpu-process", "sample-gpu-process-611.txt", null],
      ["renderer", null, "exit:1"],
      ["renderer", "sample-renderer-615.txt", null],
    ],
  );
  assert.deepEqual([summary.loadAverage, summary.memoryStatusLevel], ["{ 2.50 2.10 1.90 }", "42"]);
  assert.deepEqual(await readdir(scratchDirectory), []);

  const written = (await readdir(outputDirectory)).sort();
  assert.deepEqual(written, [
    "sample-browser-610.txt",
    "sample-gpu-process-611.txt",
    "sample-renderer-615.txt",
    "summary.json",
    "system-log-window.txt",
  ]);
  for (const name of written) {
    const text = await readFile(path.join(outputDirectory, name), "utf8");
    assert.doesNotMatch(
      text,
      /private|Hardware|--type|Command failed/,
      `${name} must not carry host paths, hardware or command lines`,
    );
    assert.equal(text.includes(scratchDirectory), false, `${name} must not name the scratch path`);
  }
  assert.match(
    await readFile(path.join(outputDirectory, "system-log-window.txt"), "utf8"),
    /^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ \d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ\n$/,
  );

  const lines = formatStallSummary(summary);
  assert.match(
    lines[0],
    /^browser-stall-diagnostics loadavg="\{ 2\.50 2\.10 1\.90 \}" memorystatus=42$/,
  );
  assert.equal(
    lines[2],
    "browser-stall-diagnostics process kind=gpu-process pid=611 ppid=610 stat=U elapsed=01:04 "
      + "cpu=0:00.01 rssKiB=20000",
  );
  assert.match(lines.at(-1) ?? "", /^browser-stall-diagnostics callGraphs=3\/4 window=/);
});

// The error Playwright 1.62 reports when a pending expect.poll reaches the test deadline,
// as the hosted macOS lane printed it for a stalled WebGPU adapter request. The test status
// is "failed", not "timedOut", because the poll gives up 250 ms before the deadline.
const kPollCutOffByTestDeadline = [
  "Error: expected all five catalog SVGs to publish real Donner-rendered thumbnails",
  "",
  "expect(received).toBe(expected) // Object.is equality",
  "",
  "Expected: 5",
  "Received: 0",
  "",
  "Call Log:",
  "- Test timeout of 30000ms exceeded",
].join("\n");

test("only a macOS test that ended at its deadline in the hosted job is recorded", () => {
  const enabled = { [kEnableVariable]: "1" };
  const failed = (duration, message) => ({
    status: "failed",
    timeout: 30_000,
    duration,
    errors: [{ message }],
  });
  // The hosted poll failure: deadline message, and a duration 250 ms short of the timeout.
  const pollCutOff = failed(29_750, kPollCutOffByTestDeadline);
  const cases = [
    ["timed out", "darwin", { status: "timedOut", timeout: 30_000, duration: 30_000 }, enabled],
    ["poll cut off by the deadline", "darwin", pollCutOff, enabled],
    [
      "deadline message, short duration",
      "darwin",
      failed(4_000, kPollCutOffByTestDeadline),
      enabled,
    ],
    ["reworded message at the deadline", "darwin", failed(29_700, "Deadline reached"), enabled],
    ["timed out, no switch", "darwin", { status: "timedOut", timeout: 30_000 }, {}],
    ["poll cut off, switch off", "darwin", pollCutOff, { [kEnableVariable]: "0" }],
    ["ordinary assertion", "darwin", failed(4_000, "Expected: 5"), enabled],
    ["just before the tolerance", "darwin", failed(29_499, "Expected: 5"), enabled],
    [
      "another timeout's message, short duration",
      "darwin",
      { ...failed(4_000, kPollCutOffByTestDeadline), timeout: 60_000 },
      enabled,
    ],
    [
      "passed at the deadline",
      "darwin",
      { status: "passed", timeout: 30_000, duration: 29_900 },
      enabled,
    ],
    [
      "interrupted",
      "darwin",
      { status: "interrupted", timeout: 30_000, duration: 29_900 },
      enabled,
    ],
    ["linux", "linux", pollCutOff, enabled],
    ["launch probe only", "darwin", pollCutOff, { [kEnableVariable]: kLaunchProbeOnly }],
  ];
  assert.deepEqual(
    cases.map(([name, platform, testInfo, env]) => [
      name,
      shouldRecordBrowserStall({ platform, testInfo, env }),
    ]),
    [
      ["timed out", true],
      ["poll cut off by the deadline", true],
      ["deadline message, short duration", true],
      ["reworded message at the deadline", true],
      ["timed out, no switch", false],
      ["poll cut off, switch off", false],
      ["ordinary assertion", false],
      ["just before the tolerance", false],
      ["another timeout's message, short duration", false],
      ["passed at the deadline", false],
      ["interrupted", false],
      ["linux", false],
      ["launch probe only", false],
    ],
  );
  assert.equal(kDeadlineToleranceMs, 500);
});

function deadlineTestInfo(outputRoot) {
  return {
    title: "first browser command",
    status: "failed",
    timeout: 30_000,
    errors: [{ message: kPollCutOffByTestDeadline }],
    duration: 30_000,
    outputPath: (name) => path.join(outputRoot, name),
  };
}

test("without the hosted switch the recorder collects and prints nothing", async () => {
  const outputRoot = await scratch("stall-inert");
  const printed = [];
  let collected = 0;
  const lines = await recordBrowserStall(deadlineTestInfo(outputRoot), {
    platform: "darwin",
    env: { TEST_TMPDIR: outputRoot },
    log: (line) => printed.push(line),
    collect: async () => {
      ++collected;
      throw new Error("must not run");
    },
  });
  assert.deepEqual([lines, printed, collected, await readdir(outputRoot)], [[], [], 0, []]);
});

const kCloseStall = { browserName: "chromium", pendingMs: 7_500, budgetMs: 18_000 };

test("a pending probe close is recorded without the web server as a browser", async () => {
  const webServer =
    "  620   500 S          01:20   0:00.10   9000 /bin/sh -c node remote-webserver.mjs";
  for (const value of ["1", kLaunchProbeOnly]) {
    const outputRoot = await scratch("close-stall");
    const printed = [];
    const sampleTimeouts = new Set();
    const run = (file, args, timeoutMs) => ({
      pid: 700,
      done: (async () => {
        if (file === "/bin/ps") {
          return { ok: true, stdout: `${webServer}\n${kProcessTable}`, error: "" };
        }
        if (file === "/usr/bin/sample") {
          sampleTimeouts.add(timeoutMs);
          await writeFile(args[args.indexOf("-file") + 1], kSampleReport);
        }
        return { ok: true, stdout: "{ 9.00 8.00 7.00 }\n40\n", error: "" };
      })(),
    });
    await recordCloseStall(kCloseStall, {
      platform: "darwin",
      env: {
        [kEnableVariable]: value,
        TEST_TMPDIR: outputRoot,
        TEST_UNDECLARED_OUTPUTS_DIR: outputRoot,
      },
      rootPid: kWorkerPid,
      log: (line) => printed.push(line),
      collect: (options) => collectBrowserStallDiagnostics({ ...options, run }),
    });
    assert.equal(
      printed[0],
      "browser-stall-diagnostics launch probe: chromium close pending for 7500 ms",
    );
    // CI selects GPU comparison reruns on this marker, which belongs to a test's deadline.
    assert.ok(!printed.some((line) => line.includes("browser-stall-diagnostics deadline")));
    assert.deepEqual(
      printed.filter((line) => / process /.test(line))
        .map((line) => /kind=(\S+) pid=(\d+)/.exec(line).slice(1)),
      [
        ["other", "620"],
        ["browser", "610"],
        ["gpu-process", "611"],
        ["utility:network.mojom.NetworkService", "612"],
        ["renderer", "613"],
        ["other", "614"],
        ["renderer", "615"],
      ],
    );
    // ps may take 3 s and the final writes 1 s of the 18 s budget.
    assert.deepEqual([...sampleTimeouts], [14_000]);
    const files = await readdir(path.join(outputRoot, "browser-close-stall-chromium"));
    assert.deepEqual(files.sort(), [
      "sample-browser-610.txt",
      "sample-gpu-process-611.txt",
      "sample-renderer-613.txt",
      "sample-renderer-615.txt",
      "summary.json",
      "system-log-window.txt",
    ]);
  }
});

test("a pending probe close is not recorded where the host may not be described", async () => {
  const outputRoot = await scratch("close-inert");
  const cases = [
    ["darwin", undefined],
    ["darwin", "0"],
    ["linux", "1"],
    ["linux", kLaunchProbeOnly],
  ];
  for (const [platform, value] of cases) {
    const lines = await recordCloseStall(kCloseStall, {
      platform,
      env: {
        TEST_TMPDIR: outputRoot,
        ...(value === undefined ? {} : { [kEnableVariable]: value }),
      },
      log: () => assert.fail("must not print"),
      collect: () => assert.fail("must not collect"),
    });
    assert.deepEqual([lines, await readdir(outputRoot)], [[], []], `${platform} ${value}`);
  }
});

test("a pending probe close that cannot be recorded prints only a fixed code", async () => {
  const outputRoot = await scratch("close-error");
  const printed = [];
  await recordCloseStall({ ...kCloseStall, budgetMs: 20 }, {
    platform: "darwin",
    env: { [kEnableVariable]: kLaunchProbeOnly, TEST_TMPDIR: outputRoot },
    log: (line) => printed.push(line),
    collect: () => new Promise(() => {}),
  });
  assert.deepEqual(printed, [
    "browser-stall-diagnostics launch probe: chromium close pending for 7500 ms",
    "browser-stall-diagnostics failed: collection-timeout",
  ]);
});

test("a failed collection prints only a fixed code", async () => {
  const outputRoot = await scratch("stall-error");
  const printed = [];
  const failure = Object.assign(
    new Error(`EACCES: permission denied, open '${outputRoot}/browser-stall/summary.json'`),
    { code: "EACCES" },
  );
  await recordBrowserStall(deadlineTestInfo(outputRoot), {
    platform: "darwin",
    env: { [kEnableVariable]: "1", TEST_TMPDIR: outputRoot },
    log: (line) => printed.push(line),
    collect: async () => {
      throw failure;
    },
  });
  assert.deepEqual(printed, [
    "browser-stall-diagnostics deadline status=failed durationMs=30000",
    "browser-stall-diagnostics failed: EACCES",
  ]);
  assert.deepEqual(
    [describeCollectionFailure(new Error(outputRoot)), describeCollectionFailure(null)],
    ["browser-stall-diagnostics failed: error", "browser-stall-diagnostics failed: error"],
  );
});

test("the recorder returns at its real deadline when collection never finishes", async () => {
  const outputRoot = await scratch("stall-budget");
  const printed = [];
  const started = Date.now();
  await recordBrowserStall(deadlineTestInfo(outputRoot), {
    platform: "darwin",
    env: { [kEnableVariable]: "1", TEST_TMPDIR: outputRoot },
    log: (line) => printed.push(line),
    collect: () => new Promise(() => {}),
    budgetMs: 200,
  });
  assert.deepEqual(printed, [
    "browser-stall-diagnostics deadline status=failed durationMs=30000",
    "browser-stall-diagnostics failed: collection-timeout",
  ]);
  const elapsedMs = Date.now() - started;
  assert.ok(elapsedMs < 5_000, `collection took ${elapsedMs} ms`);
});

test("a collection that outlives its budget writes nothing more", async (context) => {
  const outputRoot = await scratch("stall-late");
  context.mock.timers.enable({ apis: ["setTimeout"] });
  const printed = [];
  const tableStarted = Promise.withResolvers();
  const tableReleased = Promise.withResolvers();
  const sampled = [];
  const late = (file) => {
    if (file === "/bin/ps") {
      tableStarted.resolve();
      return {
        pid: 700,
        done: tableReleased.promise.then(() => ({ ok: true, stdout: kProcessTable, error: "" })),
      };
    }
    sampled.push(file);
    return { pid: 701, done: Promise.resolve({ ok: true, stdout: "", error: "" }) };
  };
  let finished;
  let signal;
  const collectedAt = Date.parse("2026-10-04T03:25:30.950Z");
  const budgetMs = 100;
  const recording = recordBrowserStall(deadlineTestInfo(outputRoot), {
    platform: "darwin",
    env: { [kEnableVariable]: "1", TEST_TMPDIR: outputRoot },
    log: (line) => printed.push(line),
    collect: (options) => {
      signal = options.signal;
      finished = collectBrowserStallDiagnostics({ ...options, run: late, now: () => collectedAt })
        .catch((error) => error.code);
      return finished;
    },
    budgetMs,
  });
  // Expire the budget while ps is pending, after the initial window has reached disk.
  await tableStarted.promise;
  context.mock.timers.tick(budgetMs - 1);
  assert.equal(signal.aborted, false);
  context.mock.timers.tick(1);
  await recording;
  const outputDirectory = path.join(outputRoot, "browser-stall");
  const windowAtDeadline = await readFile(path.join(outputDirectory, "system-log-window.txt"));
  assert.equal(windowAtDeadline.toString(), "2026-10-04T03:23:50Z 2026-10-04T03:25:32Z\n");
  tableReleased.resolve();
  assert.equal(await finished, "collection-timeout");
  assert.deepEqual(
    [printed.at(-1), sampled, await readdir(outputDirectory)],
    ["browser-stall-diagnostics failed: collection-timeout", [], ["system-log-window.txt"]],
  );
  assert.deepEqual(
    await readFile(path.join(outputDirectory, "system-log-window.txt")),
    windowAtDeadline,
  );
});

test("each Chromium regression spec installs the recorder through its hook", async () => {
  const hook = await readFile(new URL("./browser-stall-diagnostics.ts", import.meta.url), "utf8");
  assert.match(
    hook,
    /test\.afterEach\(async \(\) => \{\n\s+await recordBrowserStall\(test\.info\(\)\);\n\s+\}\);/,
  );
  for (
    const spec of [
      "browser-presentation-regression.spec.ts",
      "smoke.spec.ts",
      "standalone-geode-browser-renderer.spec.ts",
    ]
  ) {
    const source = await readFile(new URL(`./${spec}`, import.meta.url), "utf8");
    assert.match(
      source,
      /^import \{ installBrowserStallDiagnostics \} from "\.\/browser-stall-diagnostics";$/m,
      `${spec} must import the recorder hook`,
    );
    assert.match(source, /^installBrowserStallDiagnostics\(test\);$/m, `${spec} must install it`);
  }
});
