import assert from "node:assert/strict";
import test from "node:test";
import { trackLayerThumbnails } from "./layer-thumbnail-progress.mjs";

const kStallMs = 30_000;

function stats(rows, drawn, overrides = {}) {
  return {
    rowCount: rows,
    deferredCount: rows - drawn,
    skippedForCanvasInvalidationCount: 0,
    textureSnapshotCount: drawn,
    textureCount: drawn,
    renderAttempts: drawn,
    ...overrides,
  };
}

function tracker(options = {}) {
  let clock = 0;
  const observe = trackLayerThumbnails({ stallMs: kStallMs, now: () => clock, ...options });
  return (at, value) => {
    clock = at;
    return observe(value);
  };
}

test("a slow batch settles however long it takes", () => {
  const observe = tracker();
  for (let drawn = 0; drawn < 153; ++drawn) {
    assert.equal(observe(drawn * 5_000, stats(153, drawn)).state, "waiting");
  }
  assert.deepEqual(observe(765_000, stats(153, 153)), {
    state: "settled",
    rows: 153,
    drawnRows: 153,
    rowsWithTexture: 153,
    textures: 153,
    renderAttempts: 153,
    lastAdvanceMs: 765_000,
    elapsedMs: 765_000,
  });
});

test("a batch that stops reports how far it came and when", () => {
  const observe = tracker();
  observe(1_000, stats(153, 100));
  assert.equal(observe(1_000 + kStallMs - 1, stats(153, 100)).state, "waiting");
  assert.deepEqual(observe(1_000 + kStallMs, stats(153, 100)), {
    state: "stalled",
    rows: 153,
    drawnRows: 100,
    rowsWithTexture: 100,
    textures: 100,
    renderAttempts: 100,
    lastAdvanceMs: 1_000,
    elapsedMs: 31_000,
  });
});

test("a finished batch that lost one texture stalls", () => {
  const observe = tracker();
  const lost = stats(153, 153, { textureSnapshotCount: 152, textureCount: 160 });
  assert.equal(observe(0, lost).state, "waiting");
  const last = observe(kStallMs, lost);
  assert.equal(last.state, "stalled");
  assert.equal(last.drawnRows, 153);
  assert.equal(last.rowsWithTexture, 152);
});

test("a batch that keeps starting over stalls", () => {
  const observe = tracker();
  observe(0, stats(153, 40));
  for (let at = 1_000; at < kStallMs; at += 1_000) {
    assert.equal(observe(at, stats(153, (at / 1_000) % 40)).state, "waiting");
  }
  assert.equal(observe(kStallMs, stats(153, 39)).state, "stalled");
});

test("statistics that never arrive stall", () => {
  const observe = tracker();
  assert.equal(observe(0, null).state, "waiting");
  assert.equal(observe(kStallMs, undefined).state, "stalled");
});

test("rows skipped until the canvas is current are not finished", () => {
  const observe = tracker();
  const skipped = stats(153, 153, {
    skippedForCanvasInvalidationCount: 153,
    textureSnapshotCount: 0,
  });
  const seen = observe(0, skipped);
  assert.equal(seen.state, "waiting");
  assert.equal(seen.drawnRows, 0);
});

test("a required row count waits for the panel to show it", () => {
  const observe = tracker({ rows: 153 });
  assert.equal(observe(0, stats(151, 151)).state, "waiting");
  assert.equal(observe(20_000, stats(153, 151)).state, "waiting");
  assert.equal(observe(20_100, stats(153, 153)).state, "settled");
});

test("a panel with a single row is not a loaded document", () => {
  assert.equal(tracker()(0, stats(1, 1)).state, "waiting");
});
