// `node latency-gate-summary.mjs [--require-all] <test-dir-or-log>...` prints the interaction
// latency gates and completion checks recorded in the test logs as Markdown tables. Each
// responsiveness project is its own test, so the summary reads all of their logs (unsharded,
// sharded, multi-run, and retried layouts under a target's testlogs directory, or direct log
// files). A missing log means that project's test did not run: the summary names it on its own
// line, and with --require-all also exits nonzero, so a passing test step cannot hide a project
// that never ran.
//
// This command lives apart from latency-gates.mjs because the responsiveness spec imports that
// module, which must therefore stay loadable as CommonJS.

import fs from "node:fs";
import path from "node:path";
import { latencyGateSummary } from "./latency-gates.mjs";

const RUN_DIR_RE = /^(?:shard_([1-9]\d*)_of_([1-9]\d*)(?:_run_([1-9]\d*)_of_([1-9]\d*))?|run_([1-9]\d*)_of_([1-9]\d*))$/;
const ATTEMPT_LOG_RE = /^attempt_([1-9]\d*)\.log$/;

function safeLstat(entryPath) {
  try {
    return fs.lstatSync(entryPath);
  } catch {
    return null;
  }
}

function parseRunDirKey(name) {
  const match = RUN_DIR_RE.exec(name);
  if (!match) return null;
  const shard = match[1] ? Number(match[1]) : 0;
  const run = match[3] ? Number(match[3]) : (match[5] ? Number(match[5]) : 0);
  return [shard, run];
}

function compareRunDirs(a, b) {
  const keyA = parseRunDirKey(a);
  const keyB = parseRunDirKey(b);
  if (keyA[0] !== keyB[0]) return keyA[0] - keyB[0];
  if (keyA[1] !== keyB[1]) return keyA[1] - keyB[1];
  return a.localeCompare(b);
}

function collectRunDirLogs(runDir) {
  const finalLog = path.join(runDir, "test.log");
  const finalStat = safeLstat(finalLog);
  if (finalStat?.isFile()) {
    return [finalLog];
  }
  const attemptsDir = path.join(runDir, "test_attempts");
  const attemptsStat = safeLstat(attemptsDir);
  if (!attemptsStat?.isDirectory()) {
    return [];
  }
  const attempts = fs
    .readdirSync(attemptsDir)
    .map((name) => ({ name, match: ATTEMPT_LOG_RE.exec(name) }))
    .filter(({ match }) => match !== null)
    .map(({ name, match }) => ({
      attempt: Number(match[1]),
      filePath: path.join(attemptsDir, name),
    }))
    .filter(({ filePath }) => safeLstat(filePath)?.isFile())
    .sort((a, b) => a.attempt - b.attempt);
  return attempts.length > 0 ? [attempts.at(-1).filePath] : [];
}

function collectTargetLogs(targetDir) {
  const logs = [...collectRunDirLogs(targetDir)];
  const runDirs = fs
    .readdirSync(targetDir)
    .filter((name) => RUN_DIR_RE.test(name))
    .sort(compareRunDirs);
  for (const name of runDirs) {
    const child = path.join(targetDir, name);
    if (safeLstat(child)?.isDirectory()) {
      logs.push(...collectRunDirLogs(child));
    }
  }
  return logs;
}

function resolveLogs(entry) {
  if (fs.existsSync(entry)) {
    const stat = fs.statSync(entry);
    if (stat.isFile()) return { target: path.basename(path.dirname(entry)), logs: [entry] };
    if (stat.isDirectory()) return { target: path.basename(entry), logs: collectTargetLogs(entry) };
  }
  if (path.basename(entry) === "test.log") {
    const parent = path.dirname(entry);
    if (fs.existsSync(parent) && fs.statSync(parent).isDirectory()) {
      return { target: path.basename(parent), logs: collectTargetLogs(parent) };
    }
    return { target: path.basename(parent), logs: [] };
  }
  return { target: path.basename(entry), logs: [] };
}

const args = process.argv.slice(2);
const requireAll = args[0] === "--require-all";
const entries = requireAll ? args.slice(1) : args;
const resolved = entries.map(resolveLogs);
const missing = resolved.filter(({ logs }) => logs.length === 0).map(({ target }) => target);
const logs = resolved.flatMap(({ logs: files }) => files).map((file) => fs.readFileSync(file, "utf8"));
let summary = latencyGateSummary(logs.join("\n"));
for (const target of missing) {
  summary += `Missing test log for ${target}: that test did not run.\n`;
}
process.stdout.write(summary);
if (requireAll && missing.length > 0) process.exitCode = 1;
