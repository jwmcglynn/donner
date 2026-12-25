import { execFileSync, spawn } from "node:child_process";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";
import { APPLICATION_HEARTBEAT_LIMIT_MS } from "./browser-heartbeat.cjs";
import {
  kListingAttempts,
  kListingDeadlineMs,
  listWithRetries,
  processRows,
} from "./browser-process-snapshot.cjs";
export { processRows };

export function descendants(rows, rootPid) {
  const selected = new Set([rootPid]);
  let changed = true;
  while (changed) {
    changed = false;
    for (const row of rows) {
      if (selected.has(row.ppid) && !selected.has(row.pid)) {
        selected.add(row.pid);
        changed = true;
      }
    }
  }
  return rows.filter((row) => selected.has(row.pid));
}

export function ownedGroup(rows, groupId) {
  return rows.filter((row) => row.pgid === groupId);
}

// The members of the group that outlived its leader. The caller has seen the leader exit, so a
// process with the leader's number is a new one, and the group is no longer the watchdog's own.
export function leftoverMembers(rows, groupId) {
  if (rows.some((row) => row.pid === groupId)) return [];
  return ownedGroup(rows, groupId);
}

// On macOS, a child can miss a group kill that arrives while the anchor is starting it. Ends such
// children one by one. The caller checks the group again, so a failure here is not lost.
function endLeftoverMembers(listProcesses, groupId) {
  try {
    for (const row of leftoverMembers(listProcesses(), groupId)) process.kill(row.pid, "SIGKILL");
  } catch {}
}

export async function supervise(executable, args, options = {}) {
  const outputDir = options.outputDir ?? process.env.TEST_UNDECLARED_OUTPUTS_DIR;
  if (!outputDir) throw new Error("watchdog requires a scoped artifact directory");
  fs.mkdirSync(outputDir, { recursive: true });
  const configuredHeartbeat = options.heartbeatFile ?? process.env.DONNER_WATCHDOG_HEARTBEAT;
  const heartbeatFile = configuredHeartbeat
    ? path.resolve(process.env.TEST_TMPDIR ?? outputDir, configuredHeartbeat)
    : null;
  const reportFile = path.join(outputDir, "browser-watchdog.json");
  const memoryLimit = options.memoryLimit ?? 4 * 1024 * 1024 * 1024;
  const deadlineMs = options.deadlineMs ?? 900000;
  const heartbeatLimitMs = options.heartbeatLimitMs ?? APPLICATION_HEARTBEAT_LIMIT_MS;
  const unmeasuredLimitMs = options.unmeasuredLimitMs ?? (kListingDeadlineMs * kListingAttempts);
  const teardownLimitMs = options.teardownLimitMs ?? 30000;
  const sampleProcesses = options.sampleProcesses ?? processRows;
  const intervalMs = options.intervalMs ?? 1000;
  const now = options.now ?? Date.now;
  const anchor = spawn(process.execPath, [
    fileURLToPath(new URL("./browser-watchdog-anchor.mjs", import.meta.url)),
  ], {
    detached: true,
    stdio: ["ignore", "inherit", "inherit", "ipc"],
    env: { ...process.env, ...(heartbeatFile ? { DONNER_WATCHDOG_HEARTBEAT: heartbeatFile } : {}) },
  });
  const startedAt = now();
  const owned = new Map();
  const samples = [];
  const measurementFailures = [];
  let lastMeasuredAtMs = 0;
  let rootIdentity;
  let reason = null;
  let reportingError = null;
  let peakRssBytes = 0;
  let monitor;
  let stopping = false;
  let terminationIssued = false;
  // Set when the group kill fails; the group, and so the driver, may then never exit.
  let terminationError = null;
  let markTerminationFailed;
  const terminationFailed = new Promise((resolve) => {
    markTerminationFailed = resolve;
  });
  let cleanup;
  let heartbeatSessionId;
  let teardownDeadline;
  let applicationHeartbeatObserved = false;
  const receipt = () => ({
    reason,
    reportingError,
    terminationError,
    rootPid: anchor.pid,
    rootIdentity,
    peakRssBytes,
    memoryLimit,
    samples,
    measurementFailures,
    cleanup,
  });
  const writeReceipt = options.writeReceipt ?? (() => {
    fs.writeFileSync(`${reportFile}.pending`, JSON.stringify(receipt(), null, 2));
    fs.renameSync(`${reportFile}.pending`, reportFile);
  });
  const reportBestEffort = () => {
    try {
      writeReceipt();
    } catch (error) {
      reportingError = error.message;
    }
  };
  // The anchor stays alive until this group is terminated, so its group id cannot be recycled.
  const terminateGroup = () => {
    if (terminationIssued) return;
    terminationIssued = true;
    try {
      process.kill(-anchor.pid, "SIGKILL");
    } catch (error) {
      if (error.code === "ESRCH") return;
      // The group may still be running. Record that rather than throwing, so the caller's
      // cleanup and final report still run, and stop waiting for a driver that may never exit.
      terminationError = error.message;
      reason ??= `test process group termination failed: ${error.message}`;
      markTerminationFailed();
    }
  };
  const stop = (failure) => {
    if (!reason) reason = failure;
    if (stopping) return;
    stopping = true;
    clearInterval(monitor);
    try {
      terminateGroup();
    } finally {
      reportBestEffort();
    }
  };
  const onSigterm = () => stop("supervisor received SIGTERM");
  const onSigint = () => stop("supervisor received SIGINT");
  process.once("SIGTERM", onSigterm);
  process.once("SIGINT", onSigint);
  const anchorExited = new Promise((resolve) => anchor.once("exit", resolve));
  const driverExited = new Promise((resolve, reject) => {
    anchor.once("error", reject);
    anchor.on("message", (message) => {
      if (message.kind === "anchor-ready" && !stopping) {
        anchor.send({
          executable,
          args,
          preload: fileURLToPath(new URL("./browser-watchdog-child.cjs", import.meta.url)),
        }, (error) => {
          if (error && !stopping) stop(`watchdog launch failed: ${error.message}`);
        });
      }
      if (message.kind === "driver-exit") {
        resolve({ code: message.code, signal: message.signal, error: message.error });
      }
    });
    anchor.once("exit", (code, signal) => resolve({ code, signal }));
  });
  const sampleProcessTree = () => {
    let rows;
    try {
      rows = sampleProcesses();
    } catch (error) {
      // A loaded host can make one process listing slow or fail. Keep the run going until the
      // tree has gone unmeasured for longer than the unmeasured-tree limit.
      const atMs = now() - startedAt;
      measurementFailures.push({ atMs, error: error.message.slice(0, 200) });
      if (measurementFailures.length > 16) measurementFailures.shift();
      if (atMs - lastMeasuredAtMs > unmeasuredLimitMs) throw error;
      return null;
    }
    lastMeasuredAtMs = now() - startedAt;
    const root = rows.find((row) => row.pid === anchor.pid);
    if (rootIdentity && root?.start !== rootIdentity) {
      throw new Error("watchdog anchor identity changed");
    }
    if (root) rootIdentity ??= root.start;
    const current = ownedGroup(rows, anchor.pid);
    for (const row of current) owned.set(row.pid, row.start);
    const rssBytes = rows.filter((row) => owned.get(row.pid) === row.start)
      .reduce((total, row) => total + row.rssBytes, 0);
    peakRssBytes = Math.max(peakRssBytes, rssBytes);
    const atMs = now() - startedAt;
    const row = {
      atMs,
      rssBytes,
      processes: current.length,
      processRss: current.slice(0, 64).map(({ pid, ppid, pgid, rssBytes, command }) => ({
        pid,
        ppid,
        pgid,
        rssBytes,
        command,
      })),
    };
    return row;
  };
  const readApplicationHeartbeat = (row) => {
    if (heartbeatFile && fs.existsSync(heartbeatFile)) {
      row.heartbeatAgeMs = now() - fs.statSync(heartbeatFile).mtimeMs;
      const heartbeat = fs.readFileSync(heartbeatFile, "utf8");
      if (heartbeat.length < 16384) {
        try {
          row.application = JSON.parse(heartbeat);
        } catch {}
      }
    }
  };
  const validateApplicationHeartbeat = (row) => {
    if (row.application?.phase === "active") {
      const responseAtMs = row.application.atMs;
      const nowMs = now();
      if (!Number.isSafeInteger(responseAtMs) || responseAtMs <= 0 || responseAtMs > nowMs) {
        throw new Error("invalid application heartbeat timestamp");
      }
      row.heartbeatAgeMs = Math.max(row.heartbeatAgeMs, nowMs - responseAtMs);
      applicationHeartbeatObserved = true;
    } else if (row.application?.phase === "launch" || row.application?.phase === "teardown") {
      applicationHeartbeatObserved = false;
    } else if (applicationHeartbeatObserved) {
      throw new Error("invalid application heartbeat evidence");
    }
  };
  const trackHeartbeatSession = (row) => {
    const phase = row.application?.phase;
    const sessionId = row.application?.sessionId;
    // A new session, active or launching, means the previous session's teardown finished.
    const newSession = phase === "active"
      || (phase === "launch" && sessionId !== undefined);
    if (newSession && sessionId !== heartbeatSessionId) {
      heartbeatSessionId = sessionId;
      teardownDeadline = undefined;
    }
    if (row.application?.phase === "teardown") {
      heartbeatSessionId ??= row.application.sessionId;
      teardownDeadline ??= now() + teardownLimitMs;
    }
  };
  const heartbeatExpired = (row) =>
    heartbeatFile && (row.application?.phase === "active" || row.atMs > 5000)
    && (row.heartbeatAgeMs ?? row.atMs) > heartbeatLimitMs;
  const sampleLimitFailure = (row) => {
    if (row.rssBytes > memoryLimit) return "memory limit exceeded";
    if (row.atMs > deadlineMs) return "test deadline exceeded";
    if (teardownDeadline && now() > teardownDeadline) {
      return "browser teardown deadline exceeded";
    }
    if (heartbeatExpired(row)) return "test heartbeat stopped";
    return null;
  };
  const reportSample = (row) => {
    samples.push(row);
    if (samples.length > 360) samples.shift();
    const failure = sampleLimitFailure(row);
    if (failure) {
      stop(failure);
      return;
    }
    try {
      writeReceipt();
    } catch (error) {
      stop(`watchdog reporting failed: ${error.message}`);
    }
  };
  const sample = () => {
    try {
      const row = sampleProcessTree();
      const target = row ?? { atMs: now() - startedAt, rssBytes: 0 };
      readApplicationHeartbeat(target);
      validateApplicationHeartbeat(target);
      trackHeartbeatSession(target);
      if (row === null) {
        const failure = sampleLimitFailure(target);
        if (failure) stop(failure);
        return;
      }
      reportSample(row);
    } catch (error) {
      stop(`watchdog measurement failed: ${error.message}`);
    }
  };
  monitor = setInterval(sample, intervalMs);
  let exit;
  try {
    exit = await Promise.race([
      driverExited,
      terminationFailed.then(() => ({ code: null, signal: null })),
    ]);
  } finally {
    clearInterval(monitor);
    terminateGroup();
    // The anchor lives until its group is killed, so only a delivered kill lets it exit.
    if (terminationError === null) {
      await anchorExited;
    } else {
      // Release the surviving anchor's handle and IPC channel so this process can still exit.
      // A disconnect also makes the anchor end its own group, a fallback for the failed kill;
      // the cleanup checks below still decide whether the group is gone.
      anchor.removeAllListeners("message");
      if (anchor.connected) anchor.disconnect();
      anchor.unref();
    }
    const unverifiable = (failure) => {
      reportingError ??= failure;
      reason ??= `test process cleanup verification unavailable: ${failure}`;
    };
    // Group cleanup is independent of process enumeration and artifact writing.
    const listProcesses = options.cleanupProcesses ?? processRows;
    const pause = () => new Promise((resolve) => setTimeout(resolve, 10));
    let groupGone = false;
    let failedGroupListings = 0;
    for (let attempt = 0; attempt < 100; ++attempt) {
      try {
        process.kill(-anchor.pid, 0);
      } catch (error) {
        if (error.code === "ESRCH") {
          groupGone = true;
          break;
        }
        // Any other probe failure leaves the group's state unknown. Throwing here would skip
        // the rest of this cleanup and replace the driver's own outcome, so fail closed.
        if (error.code !== "EPERM") {
          unverifiable(`group probe failed: ${error.message}`);
          break;
        }
        // A denied probe needs a process listing to show that the group is gone.
        try {
          if (ownedGroup(listProcesses(), anchor.pid).length === 0) {
            groupGone = true;
            break;
          }
        } catch (listingError) {
          if (++failedGroupListings === kListingAttempts) {
            unverifiable(`group enumeration failed: ${listingError.message}`);
            break;
          }
        }
      }
      // The group still exists. Members that got the kill may need a moment to end.
      if (terminationError === null && attempt % 20 === 19) {
        endLeftoverMembers(listProcesses, anchor.pid);
      }
      await pause();
    }
    let survivors = null;
    try {
      survivors = listWithRetries(listProcesses).filter((row) => owned.get(row.pid) === row.start)
        .map((row) => row.pid);
    } catch (error) {
      unverifiable(`survivor enumeration failed: ${error.message}`);
    }
    cleanup = { groupGone, survivors };
    if (!groupGone || survivors === null || survivors.length) {
      reason ??= "test process cleanup incomplete";
    }
    process.removeListener("SIGTERM", onSigterm);
    process.removeListener("SIGINT", onSigint);
    reportBestEffort();
    if (reportingError) reason ??= "watchdog final reporting failed";
  }
  return { ...receipt(), exit, reportFile };
}

/**
 * What the browser host offers a headed browser, for the run log: on macOS, whether this user has
 * a GUI session that a browser could be launched into. Null on other platforms.
 * @param {{
 *   platform?: string,
 *   launchctl?: string,
 *   uid?: number,
 *   execFile?: typeof execFileSync,
 * }} options
 * @returns {{ uid: number, guiNamespaceAvailable: boolean } | null}
 */
export function browserHostCapability({
  platform = process.platform,
  launchctl = "/bin/launchctl",
  uid = process.getuid(),
  execFile = execFileSync,
} = {}) {
  if (platform !== "darwin") return null;
  let guiNamespaceAvailable = false;
  try {
    execFile(launchctl, ["print", `gui/${uid}`], { stdio: "ignore", timeout: 1000 });
    guiNamespaceAvailable = true;
  } catch {}
  return { uid, guiNamespaceAvailable };
}

if (process.argv[1] && import.meta.url === pathToFileURL(fs.realpathSync(process.argv[1])).href) {
  const executable = process.env.DONNER_WATCHDOG_DRIVER;
  if (!executable) throw new Error("DONNER_WATCHDOG_DRIVER is required");
  const spec = process.env.DONNER_WATCHDOG_SPEC;
  const config = process.env.DONNER_WATCHDOG_CONFIG;
  if (!spec || !config) throw new Error("watchdog requires the declared browser test and config");
  const args = [
    "test",
    path.resolve(spec),
    `--config=${path.resolve(config)}`,
    ...process.argv.slice(2),
  ];
  const capability = browserHostCapability();
  if (capability) console.log(`browser host capability ${JSON.stringify(capability)}`);
  const result = await supervise(path.resolve(executable), args);
  process.exitCode = result.reason ? 1 : (result.exit.code ?? 1);
}
