const { execFileSync } = require("node:child_process");
const fs = require("node:fs");
const path = require("node:path");

/**
 * Stall-guard deadline for a single process-table listing. A loaded CI host can take several
 * seconds to run `/bin/ps` or scan `/proc`; this caps a genuinely hung listing without aborting
 * healthy runs under load.
 */
exports.kListingDeadlineMs = 10_000;

function darwinProcessRows({
  measurementBudgetMs = exports.kListingDeadlineMs,
  execFile = execFileSync,
} = {}) {
  const output = execFile("/bin/ps", ["-axo", "pid=,ppid=,pgid=,rss=,lstart=,comm="], {
    encoding: "utf8",
    timeout: measurementBudgetMs,
    maxBuffer: 4 * 1024 * 1024,
  });
  return output.trim().split("\n").map((line) => {
    const match = line.match(
      /^\s*(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+([A-Za-z]{3}\s+[A-Za-z]{3}\s+\d{1,2}\s+\d{2}:\d{2}:\d{2}\s+\d{4})\s+(.+)$/,
    );
    if (!match) throw new Error("unreadable process identity");
    return {
      pid: Number(match[1]),
      ppid: Number(match[2]),
      pgid: Number(match[3]),
      rssBytes: Number(match[4]) * 1024,
      start: match[5],
      command: path.basename(match[6]),
    };
  });
}

exports.processRows = function processRows({
  platform = process.platform,
  procRoot = "/proc",
  now = () => performance.now(),
  measurementBudgetMs = exports.kListingDeadlineMs,
  maxSnapshotBytes = 4 * 1024 * 1024,
  maxEntries = 65536,
  execFile = execFileSync,
} = {}) {
  if (platform !== "linux") return darwinProcessRows({ measurementBudgetMs, execFile });
  const started = now();
  let entries = 0;
  let bytes = 0;
  const rows = [];
  const checkBudget = () => {
    if (now() - started > measurementBudgetMs) {
      throw new Error("process measurement deadline exceeded");
    }
  };
  const read = (file) => {
    checkBudget();
    const text = fs.readFileSync(file, "utf8");
    if (Buffer.byteLength(text) > 65536) throw new Error("process file byte limit exceeded");
    checkBudget();
    return text;
  };
  const parse = (raw, name) => {
    const begin = raw.indexOf("(");
    const end = raw.lastIndexOf(")");
    const fields = raw.slice(end + 1).trim().split(/\s+/);
    if (
      begin < 1 || end <= begin || fields.length < 22
      || Number(raw.slice(0, begin).trim()) !== Number(name) || !/^\d+$/.test(fields[19])
      || !/^\d{1,10}$/.test(fields[6]) || Number(fields[6]) > 0xffffffff
      || !/^\d{1,10}$/.test(fields[17]) || Number(fields[17]) > 0x7fffffff
    ) {
      throw new Error("unreadable process identity");
    }
    return { fields, command: path.basename(raw.slice(begin + 1, end)) };
  };
  const listing = fs.opendirSync(procRoot);
  let closeError;
  try {
    for (let entry = listing.readSync(); entry !== null; entry = listing.readSync()) {
      checkBudget();
      if (++entries > maxEntries) throw new Error("process snapshot entry limit exceeded");
      const name = entry.name;
      if (!/^\d+$/.test(name)) continue;
      const directory = path.join(procRoot, name);
      try {
        const before = parse(read(path.join(directory, "stat")), name);
        const status = read(path.join(directory, "status"));
        const after = parse(read(path.join(directory, "stat")), name);
        if (before.fields[19] !== after.fields[19]) continue;
        const fields = after.fields;
        const rss = status.match(/^VmRSS:\s+(\d+)\s+kB$/m);
        // exit_mm can clear memory before a single-thread task reaches zombie state.
        const releasedDuringExit = (Number(fields[6]) & 0x4) !== 0 && Number(fields[17]) === 1;
        if (
          !rss
          && (/^VmRSS:/m.test(status)
            || (!releasedDuringExit && !["Z", "X"].includes(fields[0]) && fields[2] !== "0"))
          && fs.statSync(directory).uid === process.getuid()
        ) {
          throw new Error(
            `unreadable process RSS (pid=${Number(name)} state=${
              /^[A-Za-z]$/.test(fields[0]) ? fields[0] : "invalid"
            } flags=${Number(fields[6])} threads=${Number(fields[17])})`,
          );
        }
        const row = {
          pid: Number(name),
          ppid: Number(fields[1]),
          pgid: Number(fields[2]),
          start: fields[19],
          rssBytes: rss ? Number(rss[1]) * 1024 : 0,
          command: after.command,
        };
        if (
          ![row.pid, row.ppid, row.pgid, row.rssBytes].every((value) =>
            Number.isSafeInteger(value) && value >= 0
          ) || row.pid === 0
        ) {
          throw new Error("unreadable process identity");
        }
        bytes += Buffer.byteLength(JSON.stringify(row));
        if (bytes > maxSnapshotBytes) throw new Error("process snapshot byte limit exceeded");
        rows.push(row);
      } catch (error) {
        if (["ENOENT", "ESRCH"].includes(error.code)) continue;
        if (error.code === "EACCES" && fs.statSync(directory).uid !== process.getuid()) continue;
        throw error;
      }
    }
  } finally {
    try {
      listing.closeSync();
    } catch (error) {
      closeError = error;
    }
  }
  if (closeError) throw closeError;
  checkBudget();
  return rows;
};

/**
 * Process listings tried before a caller treats the tree as unmeasurable: a loaded host can make
 * one listing slow or fail.
 */
exports.kListingAttempts = 3;

/**
 * Calls \p list until it succeeds, at most \p attempts times, and rethrows the last failure.
 * Callers that act on the rows still fail closed when no listing succeeds.
 */
exports.listWithRetries = function listWithRetries(list, attempts = exports.kListingAttempts) {
  for (let attempt = 1;; ++attempt) {
    try {
      return list();
    } catch (error) {
      if (attempt >= attempts) throw error;
    }
  }
};
