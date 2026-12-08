import { spawn } from "node:child_process";

const ownerPid = process.ppid;
let child = null;
let terminating = false;

const sendMessage = (message) => {
  if (!process.connected) return;
  try {
    process.send?.(message);
  } catch {}
};

const recordTerminationError = (scope, error) => {
  const code = error?.code ?? "unknown";
  process.stderr.write(`browser-watchdog-anchor: ${scope} failed (${code}): ${error.message}\n`);
  process.exitCode = 1;
};

const terminateGroup = () => {
  if (terminating) return;
  terminating = true;
  clearInterval(parentCheck);
  process.removeListener("disconnect", terminateGroup);
  process.removeListener("SIGTERM", terminateGroup);
  process.removeListener("SIGINT", terminateGroup);
  process.removeListener("message", onMessage);

  try {
    process.kill(-process.pid, "SIGKILL");
  } catch (error) {
    if (error.code !== "ESRCH") {
      recordTerminationError("group termination", error);
    }
  }

  // If the group kill did not end this process, fall back to terminating the spawned driver
  // directly and release handles so the anchor finishes bounded cleanup instead of crashing.
  if (child && child.exitCode === null && child.signalCode === null && child.pid) {
    try {
      process.kill(child.pid, "SIGKILL");
    } catch (error) {
      if (error.code !== "ESRCH") {
        recordTerminationError("driver termination", error);
      }
    }
    child.unref();
  }

  if (process.connected) {
    try {
      process.disconnect();
    } catch {}
  }
};

const parentCheck = setInterval(() => {
  if (process.ppid !== ownerPid) terminateGroup();
}, 100);

const onMessage = ({ executable, args, preload }) => {
  if (terminating) return;
  child = spawn(executable, args, {
    detached: false,
    stdio: "inherit",
    env: {
      ...process.env,
      DONNER_WATCHDOG_GROUP: String(process.pid),
      NODE_OPTIONS: `--require=${preload}`,
    },
  });
  child.once(
    "error",
    (error) => sendMessage({ kind: "driver-exit", code: 127, error: error.message }),
  );
  child.once("exit", (code, signal) => sendMessage({ kind: "driver-exit", code, signal }));
};

process.once("disconnect", terminateGroup);
process.once("SIGTERM", terminateGroup);
process.once("SIGINT", terminateGroup);
process.once("message", onMessage);
sendMessage({ kind: "anchor-ready" });
