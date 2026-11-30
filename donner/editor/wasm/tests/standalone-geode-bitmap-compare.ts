import { type BitmapComparatorResult, runBitmapComparator } from "./browser-bitmap-comparator";

/**
 * Run one comparison of standalone-geode-browser-renderer.spec.ts through the shared pixelmatch
 * comparator. Returns whether the images matched; throws, prefixed with `description`, when the
 * comparator cannot run or does not complete its case.
 *
 * @param description What the comparison checks, used as the prefix of any error.
 * @param comparator The native comparator executable.
 * @param reportPath Where the comparator writes its JSON report.
 * @param comparison The comparator's DONNER_* inputs.
 * @param inheritedEnvironment Environment the comparator starts from.
 */
export function compareStandaloneGeodeBitmaps(
  description: string,
  comparator: string,
  reportPath: string,
  comparison: Record<string, string>,
  inheritedEnvironment: NodeJS.ProcessEnv = process.env,
): BitmapComparatorResult {
  try {
    return runBitmapComparator({
      executable: comparator,
      comparison,
      reportPath,
      inheritedEnvironment,
    });
  } catch (error) {
    throw new Error(`${description}: ${error instanceof Error ? error.message : String(error)}`);
  }
}
