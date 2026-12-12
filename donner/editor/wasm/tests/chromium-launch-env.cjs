const { mkdirSync } = require("node:fs");
const path = require("node:path");

// Pre-create the macOS Library directories Chrome for Testing accesses under HOME so macOS does
// not attach system deny-delete ACLs when creating them on demand.
const kDarwinHomeFolders = ["Library/Application Support", "Library/Caches"];

function chromiumLaunchEnvironment(
  environment = process.env,
  temporary = environment.TEST_TMPDIR,
  platform = process.platform,
) {
  if (!temporary) return { ...environment };
  if (!path.isAbsolute(temporary)) throw new Error("TEST_TMPDIR must be absolute");
  // Crashpad ignores Chromium's per-launch user-data-dir.
  const directory = path.join(temporary, "chromium-crashpad");
  mkdirSync(directory, { recursive: true, mode: 0o700 });
  const result = { ...environment, BREAKPAD_DUMP_LOCATION: directory };
  if (platform === "darwin") {
    // Isolate HOME and XDG_CACHE_HOME under TEST_TMPDIR so parallel macOS Bazel jobs
    // do not contend on shared ~/Library directories during Chrome for Testing startup.
    const home = path.join(temporary, "chromium-home");
    const cache = path.join(temporary, "chromium-cache");
    mkdirSync(home, { recursive: true, mode: 0o700 });
    for (const folder of kDarwinHomeFolders) {
      mkdirSync(path.join(home, folder), { recursive: true, mode: 0o700 });
    }
    mkdirSync(cache, { recursive: true, mode: 0o700 });
    result.HOME = home;
    result.XDG_CACHE_HOME = cache;
  }
  return result;
}

function launchChromiumForTest(browserType, options = {}) {
  const environment = options.env ?? process.env;
  return browserType.launch({
    ...options,
    env: chromiumLaunchEnvironment(environment, environment.TEST_TMPDIR ?? process.env.TEST_TMPDIR),
  });
}

module.exports = { chromiumLaunchEnvironment, launchChromiumForTest };
