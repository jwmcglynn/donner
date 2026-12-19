import { expect, test, type Page } from "@playwright/test";
import { execFileSync } from "node:child_process";
import { mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { PNG } from "pngjs";
import { compareStandaloneGeodeBitmaps } from "./standalone-geode-bitmap-compare";

interface DonnerMetrics {
  canvasWidth: number;
  canvasHeight: number;
  pillWidth: number;
  pillHeight: number;
  iconVisible: boolean;
  iconX: number;
  iconY: number;
  iconWidth: number;
  iconHeight: number;
  arrowX: number;
  arrowY: number;
  arrowWidth: number;
  arrowHeight: number;
  labelX: number;
  labelY: number;
  labelWidth: number;
  labelHeight: number;
  labelAdvance: number;
}

interface PillVariantCase {
  name: string;
  inset?: string;
  icon?: string;
  label?: string;
}

const CASES: PillVariantCase[] = [
  { name: "leading_inset8" },
  { name: "leading_inset12", inset: "12px" },
  { name: "trailing_inset8", icon: "trailing" },
  { name: "none_inset8", icon: "none" },
  { name: "edited_saved_roundtrip", inset: "12px", icon: "trailing", label: "Save changes" },
];

function requireEnv(name: string): string {
  const value = process.env[name];
  if (!value) {
    throw new Error(`${name} must be supplied by the Bazel test target`);
  }
  return resolve(value);
}

// The pill reaches the image edge. Give pixelmatch one transparent neighbor on every side
// so its existing anti-aliasing detector can classify curved pixels even at the image boundary.
function addTransparentBorder(inputPath: string, outputPath: string): void {
  const original = PNG.sync.read(readFileSync(inputPath));
  const padded = new PNG({ width: original.width + 2, height: original.height + 2 });
  padded.data.fill(0);
  PNG.bitblt(original, padded, 0, 0, original.width, original.height, 1, 1);
  writeFileSync(outputPath, PNG.sync.write(padded));
}

// Ask Chromium to rasterize the SVG into a software canvas. The headless screenshot protocol
// requires a compositor surface that may be unavailable on a remote Darwin worker.
async function captureChromiumSvg(
  page: Page,
  outputPath: string,
  width: number,
  height: number,
): Promise<void> {
  const png = await page.evaluate(async ({ width, height }) => {
    const svg = document.querySelector("svg") as SVGSVGElement;
    const bounds = svg.getBoundingClientRect();
    const snapshot = svg.cloneNode(true) as SVGSVGElement;
    snapshot.setAttribute("width", String(bounds.width));
    snapshot.setAttribute("height", String(bounds.height));

    const source = new XMLSerializer().serializeToString(snapshot);
    const image = new Image();
    image.src = "data:image/svg+xml;charset=utf-8," + encodeURIComponent(source);
    await image.decode();

    const canvas = document.createElement("canvas");
    canvas.width = width;
    canvas.height = height;
    const context = canvas.getContext("2d", { willReadFrequently: true });
    if (!context) {
      throw new Error("Could not create the Chromium SVG reference canvas");
    }
    context.drawImage(image, 0, 0);
    return canvas.toDataURL("image/png");
  }, { width, height });
  writeFileSync(outputPath, Buffer.from(png.slice("data:image/png;base64,".length), "base64"));
}

test("Donner optical pill layout, text metrics, and shape rendering match Chromium across variants", async ({
  page,
}) => {
  const helper = requireEnv("DONNER_OPTICAL_PILL_ORACLE");
  const fixtureSvg = requireEnv("DONNER_OPTICAL_PILL_SVG");
  const comparator = requireEnv("DONNER_BROWSER_GOLDEN_COMPARE");
  const baselineRoot = dirname(requireEnv("DONNER_OPTICAL_PILL_BASELINE_MARKER"));
  const macosLane = process.env.DONNER_CI_MACOS_LANE;
  const chromiumBaselineRoot = ["hosted", "macos-ci", "remote-shadow", "self-hosted-vm"]
    .includes(macosLane ?? "")
    ? join(baselineRoot, "macos_vm")
    : baselineRoot;
  const outputRoot = resolve(
    process.env.TEST_UNDECLARED_OUTPUTS_DIR || process.env.TEST_TMPDIR || "/tmp",
  );
  mkdirSync(outputRoot, { recursive: true });

  for (const variant of CASES) {
    const svgOut = join(outputRoot, `${variant.name}.svg`);
    const donnerPng = join(outputRoot, `${variant.name}_donner.png`);
    const donnerFullPng = join(outputRoot, `${variant.name}_donner_full.png`);
    const browserPng = join(outputRoot, `${variant.name}_chromium.png`);
    const browserFullPng = join(outputRoot, `${variant.name}_chromium_full.png`);
    const jsonOut = join(outputRoot, `${variant.name}_donner.json`);
    const reportOut = join(outputRoot, `${variant.name}_compare.json`);

    const args = [
      "--svg",
      fixtureSvg,
      "--png-out",
      donnerPng,
      "--full-png-out",
      donnerFullPng,
      "--json-out",
      jsonOut,
      "--svg-out",
      svgOut,
    ];
    if (variant.inset) args.push("--inset", variant.inset);
    if (variant.icon) args.push("--icon", variant.icon);
    if (variant.label) args.push("--label", variant.label);

    execFileSync(helper, args, { stdio: "inherit" });
    const donner: DonnerMetrics = JSON.parse(readFileSync(jsonOut, "utf8"));
    const svgSource = readFileSync(svgOut, "utf8");

    await page.setContent(
      `<!doctype html>
      <html><head><style>
        html, body { margin: 0; padding: 0; background: transparent; }
        svg { display: block; }
      </style></head><body>${svgSource}</body></html>`,
      { waitUntil: "load" },
    );
    const browserFontLoaded = await page.evaluate(async () => {
      await document.fonts.ready;
      const faces = await document.fonts.load('16px "PillSans"', "Continue");
      return faces.length > 0 && faces.every((face) => face.status === "loaded")
        && document.fonts.check('16px "PillSans"', "Continue");
    });
    expect(browserFontLoaded, `${variant.name} embedded PillSans loaded in Chromium`).toBe(true);

    const browser = await page.evaluate(() => {
      const svg = document.querySelector("svg") as SVGSVGElement;
      const pill = document.querySelector("#pill") as SVGRectElement;
      const icon = document.querySelector("#icon") as SVGGElement;
      const iconDisc = document.querySelector("#icon-disc") as SVGCircleElement;
      const iconArrow = document.querySelector("#icon path") as SVGPathElement;
      const label = document.querySelector("#label") as SVGTextElement;
      // Keep glyph hinting and subpixel color smoothing independent of macOS defaults.
      label.style.setProperty("-webkit-font-smoothing", "antialiased");

      const svgRect = svg.getBoundingClientRect();
      const pillRect = pill.getBoundingClientRect();
      const iconStyle = getComputedStyle(icon);
      const iconVisible = iconStyle.display !== "none";
      const iconRect = iconDisc.getBoundingClientRect();
      const arrowRect = iconArrow.getBoundingClientRect();
      const labelRect = label.getBoundingClientRect();
      return {
        svgWidth: svgRect.width,
        svgHeight: svgRect.height,
        pillWidth: pillRect.width,
        pillHeight: pillRect.height,
        iconVisible,
        iconX: iconRect.x - svgRect.x,
        iconY: iconRect.y - svgRect.y,
        iconWidth: iconRect.width,
        iconHeight: iconRect.height,
        arrowX: arrowRect.x - svgRect.x,
        arrowY: arrowRect.y - svgRect.y,
        arrowWidth: arrowRect.width,
        arrowHeight: arrowRect.height,
        labelX: labelRect.x - svgRect.x,
        labelY: labelRect.y - svgRect.y,
        labelWidth: labelRect.width,
        labelHeight: labelRect.height,
        labelAdvance: label.getComputedTextLength(),
      };
    });

    expect(Math.abs(donner.pillWidth - browser.pillWidth), `${variant.name} pillWidth`).toBeLessThan(
      0.75,
    );
    expect(
      Math.abs(donner.pillHeight - browser.pillHeight),
      `${variant.name} pillHeight`,
    ).toBeLessThan(0.25);
    expect(
      Math.abs(donner.canvasWidth - Math.round(browser.svgWidth)),
      `${variant.name} canvasW`,
    ).toBeLessThanOrEqual(1);
    expect(
      Math.abs(donner.canvasHeight - Math.round(browser.svgHeight)),
      `${variant.name} canvasH`,
    ).toBeLessThanOrEqual(1);
    expect(donner.iconVisible, `${variant.name} iconVisible`).toBe(browser.iconVisible);
    if (donner.iconVisible) {
      expect(Math.abs(donner.iconX - browser.iconX), `${variant.name} iconX`).toBeLessThan(0.75);
      expect(Math.abs(donner.iconY - browser.iconY), `${variant.name} iconY`).toBeLessThan(0.25);
      expect(Math.abs(donner.iconWidth - browser.iconWidth), `${variant.name} iconW`).toBeLessThan(
        0.25,
      );
      expect(
        Math.abs(donner.iconHeight - browser.iconHeight),
        `${variant.name} iconH`,
      ).toBeLessThan(0.25);
      expect(Math.abs(donner.arrowX - browser.arrowX), `${variant.name} arrowX`).toBeLessThan(0.75);
      expect(Math.abs(donner.arrowY - browser.arrowY), `${variant.name} arrowY`).toBeLessThan(0.25);
      expect(
        Math.abs(donner.arrowWidth - browser.arrowWidth),
        `${variant.name} arrowW`,
      ).toBeLessThan(0.25);
      expect(
        Math.abs(donner.arrowHeight - browser.arrowHeight),
        `${variant.name} arrowH`,
      ).toBeLessThan(0.25);
    }
    expect(
      Math.abs(donner.labelX - browser.labelX),
      `${variant.name} labelX`,
    ).toBeLessThan(1.5);
    expect(
      Math.abs(donner.labelY - browser.labelY),
      `${variant.name} labelY`,
    ).toBeLessThan(1.5);
    expect(
      Math.abs(donner.labelWidth - browser.labelWidth),
      `${variant.name} labelWidth`,
    ).toBeLessThan(1.5);
    expect(
      Math.abs(donner.labelHeight - browser.labelHeight),
      `${variant.name} labelHeight`,
    ).toBeLessThan(2.5);
    expect(
      Math.abs(donner.labelAdvance - browser.labelAdvance),
      `${variant.name} labelAdvance`,
    ).toBeLessThan(1.0);

    await captureChromiumSvg(page, browserFullPng, donner.canvasWidth, donner.canvasHeight);

    for (const [engine, actual, goldenRoot] of [
      ["donner", donnerFullPng, baselineRoot],
      ["chromium", browserFullPng, chromiumBaselineRoot],
    ] as const) {
      const fullComparison = compareStandaloneGeodeBitmaps(
        `${variant.name} ${engine} full fixture baseline`,
        comparator,
        join(outputRoot, `${variant.name}_${engine}_full_compare.json`),
        {
          DONNER_ACTUAL_PNG: actual,
          DONNER_GOLDEN_PNG: join(goldenRoot, `${variant.name}_${engine}.png`),
        },
      );
      // Preserve every failing variant's capture so cross-host differences can be compared.
      expect.soft(fullComparison.matched, `[${variant.name} ${engine}] ${fullComparison.detail}`)
        .toBe(true);
    }

    // Preserve the direct independent-engine shape gate at zero non-AA mismatched pixels. Full
    // visible-label output is pinned separately above for each engine at pixel identity.
    await page.evaluate(() => {
      const label = document.querySelector("#label") as SVGTextElement | null;
      if (label) {
        label.style.visibility = "hidden";
      }
    });
    await captureChromiumSvg(page, browserPng, donner.canvasWidth, donner.canvasHeight);

    const donnerShape = join(outputRoot, `${variant.name}_donner_shape_with_border.png`);
    const browserShape = join(outputRoot, `${variant.name}_chromium_shape_with_border.png`);
    addTransparentBorder(donnerPng, donnerShape);
    addTransparentBorder(browserPng, browserShape);

    const comparison = compareStandaloneGeodeBitmaps(
      `${variant.name} Donner vs Chromium shape rendering`,
      comparator,
      reportOut,
      {
        DONNER_BROWSER_COMPARE_MODE: "cross_engine_reference",
        DONNER_ACTUAL_PNG: donnerShape,
        DONNER_EXPECTED_PNG: browserShape,
      },
    );
    expect(comparison.matched, `[${variant.name}] ${comparison.detail}`).toBe(true);
  }
});
