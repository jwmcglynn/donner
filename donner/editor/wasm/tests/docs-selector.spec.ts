import {test, expect, type Page} from '@playwright/test';
import fs from 'node:fs';

// The fixture names the path that it composed the site for.
const {base, files}: {base: string; files: Record<string, string>} =
  JSON.parse(fs.readFileSync(process.env.DONNER_DOCS_FIXTURE!, 'utf8'));
const site = `http://localhost${base}`;

async function serveSite(page: Page) {
  await page.route(`${site}**`, async route => {
    const key = new URL(route.request().url()).pathname.replace(base, '');
    const body = files[key];
    const contentType = key.endsWith('.js') ? 'application/javascript' : key.endsWith('.css') ? 'text/css'
      : key.endsWith('.json') ? 'application/json' : 'text/html';
    await route.fulfill({status: body === undefined ? 404 : 200, contentType, body: body ?? 'Missing'});
  });
}

// Without a verified version list the links take the place of the select, which cannot act.
async function expectUsableLinks(page: Page) {
  const link = page.locator('.docs-version-links').getByRole('link', {name: '0.8.0', exact: true});
  await expect(link).toBeVisible();
  await expect(link).toHaveAttribute('href', `${base}0.8.0/index.html`);
  await expect(page.locator('#docs-version-select')).toBeHidden();
}

// Draws the page from scratch first: repainting only a part of it can round the antialiased corners
// of the select differently.
async function fullScreenshot(page: Page): Promise<Buffer> {
  await page.evaluate(() => {
    document.body.style.display = 'none';
    void document.body.offsetWidth;
    document.body.style.display = '';
  });
  return page.screenshot({animations: 'disabled'});
}

// Doxygen keeps the outline width in the storage if the browser has `window.chrome`, as Chromium
// does, and in a cookie otherwise, as in Firefox and Safari.
async function storeOutlineWidth(page: Page, width: number, store: 'storage' | 'cookie' = 'storage') {
  if (store === 'cookie') await page.context().addCookies([{name: 'doxygen_pagenav', value: String(width), url: site}]);
  await page.addInitScript(({width, store}) => {
    Object.assign(window, {chrome: store === 'storage' ? {} : undefined});
    if (store === 'storage') localStorage.setItem('doxygen_pagenav', String(width));
  }, {width, store});
}

// Holds the version list back until the returned function is called.
async function holdVersionList(page: Page): Promise<() => void> {
  let release = () => {};
  const released = new Promise<void>(resolve => { release = resolve; });
  await page.route('**/_docs/versions.json', async route => { await released; await route.fallback(); });
  return release;
}

type Box = {x: number; y: number; width: number; height: number};

function overlaps(a: Box, b: Box): boolean {
  return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height && b.y < a.y + a.height;
}

async function boxOf(page: Page, selector: string): Promise<Box> {
  const box = await page.locator(selector).first().boundingBox();
  expect(box, selector).not.toBeNull();
  return box!;
}

test.beforeEach(async ({page}) => serveSite(page));

test('switches the same nested page and preserves a valid section', async ({page}) => {
  await page.goto(`${site}main/api/type.html#member`);
  const selector = page.getByLabel('Documentation version');
  await expect(selector).toBeEnabled();
  await selector.selectOption('0.8.0');
  await expect(page).toHaveURL(`${site}0.8.0/api/type.html#member`);
  await expect(selector).toHaveValue('0.8.0');
});

test('missing pages fall back to the target index with a dismissible notice', async ({page}) => {
  await page.goto(`${site}main/main-only.html`);
  await page.getByLabel('Documentation version').selectOption('0.8.0');
  await expect(page).toHaveURL(/\/0\.8\.0\/index.html\?docs-missing=main-only.html$/);
  await expect(page.getByRole('status')).toContainText('main-only.html');
  await page.getByRole('button', {name: 'Dismiss'}).click();
  await expect(page.getByRole('status')).toHaveCount(0);
});

test('missing sections do not leave a stale fragment', async ({page}) => {
  await page.goto(`${site}main/api/type.html#new-section`);
  await page.getByLabel('Documentation version').selectOption('0.8.0');
  await expect(page).toHaveURL(`${site}0.8.0/api/type.html?docs-anchor-missing=1`);
  await expect(page.getByRole('status')).toContainText('does not contain the section');
});

test('legacy root pages move to the stable release and switch into main', async ({page}) => {
  await page.goto(`${site}api/type.html?from=link#member`);
  await expect(page).toHaveURL(`${site}0.8.0/api/type.html?from=link#member`);
  await expect(page.getByLabel('Documentation version')).toHaveValue('0.8.0');
  await page.getByLabel('Documentation version').selectOption('main');
  await expect(page).toHaveURL(`${site}main/api/type.html#member`);
});

test('legacy root pages move to the stable release without scripts', async ({browser}) => {
  const context = await browser.newContext({javaScriptEnabled: false});
  const page = await context.newPage();
  await serveSite(page);
  await page.goto(`${site}api/type.html`);
  await expect(page).toHaveURL(`${site}0.8.0/api/type.html`);
  await context.close();
});

test('failed metadata keeps usable index navigation', async ({page}) => {
  await page.route('**/_docs/versions.json', route => route.fulfill({status: 503, body: 'Unavailable'}));
  await page.goto(`${site}main/index.html`);
  await expect(page.getByLabel('Documentation version')).toBeDisabled();
  await expectUsableLinks(page);
});

test('an unusable version list, a missing script and disabled scripts keep usable index navigation', async ({page, browser}) => {
  await page.route('**/_docs/versions.json', route => route.fulfill({contentType: 'application/json', body: '{"schema":1,"versions":{}}'}));
  await page.goto(`${site}main/outline.html`);
  await expectUsableLinks(page);

  await page.route('**/_docs/selector.js', route => route.fulfill({status: 404, body: 'Missing'}));
  await page.goto(`${site}main/outline.html`);
  await expectUsableLinks(page);

  const context = await browser.newContext({javaScriptEnabled: false});
  const plain = await context.newPage();
  await serveSite(plain);
  await plain.goto(`${site}main/outline.html`);
  await expectUsableLinks(plain);
  await context.close();
});

test('a browser that cannot limit the wait for the version list keeps usable index navigation', async ({page}) => {
  await page.addInitScript(() => { Reflect.deleteProperty(AbortSignal, 'timeout'); });
  await page.goto(`${site}main/outline.html`);
  await expectUsableLinks(page);
});

test('a version list that takes too long keeps usable index navigation', async ({page}) => {
  // The script waits for the time that it asks for; only its length is shortened.
  await page.addInitScript(() => {
    const timeout = AbortSignal.timeout.bind(AbortSignal);
    const requested: number[] = [];
    Object.assign(window, {requestedTimeouts: requested});
    AbortSignal.timeout = milliseconds => { requested.push(milliseconds); return timeout(1); };
  });
  const release = await holdVersionList(page);
  await page.goto(`${site}main/outline.html`);
  await expectUsableLinks(page);
  expect(await page.evaluate(() => (window as unknown as {requestedTimeouts: number[]}).requestedTimeouts)).toEqual([10000]);
  // The list arrives after all, and later requests of the page are answered.
  release();
  await page.evaluate(() => fetch('no-outline.html').then(response => response.text()));
  await expectUsableLinks(page);
  await expect(page.locator('#docs-version-select')).toBeDisabled();
});

test('a version list that does not match the page keeps usable index navigation', async ({page}) => {
  const manifest = JSON.parse(files['_docs/versions.json']);
  manifest.versions['0.9.0'] = manifest.versions['0.8.0'];
  delete manifest.versions['0.8.0'];
  manifest.stable = '0.9.0';
  await page.route('**/_docs/versions.json', route => route.fulfill({contentType: 'application/json', body: JSON.stringify(manifest)}));
  await page.goto(`${site}main/outline.html`);
  await expectUsableLinks(page);
});

test('blocked storage leaves the default outline width and a usable selector', async ({page}) => {
  await page.setViewportSize({width: 1600, height: 900});
  await page.addInitScript(() => {
    const errors: string[] = [];
    // Doxygen's own script reads the storage later, in a promise, which does not report here.
    addEventListener('error', event => errors.push(event.message));
    Object.assign(window, {chrome: {}, scriptErrors: errors});
    Object.defineProperty(window, 'localStorage', {get() { throw new DOMException('Blocked', 'SecurityError'); }});
  });
  await page.goto(`${site}main/outline.html`);
  await expect(page.locator('#docs-version-select')).toBeEnabled();
  expect((await boxOf(page, '#page-nav')).width).toBe(335);
  expect(await page.evaluate(() => (window as unknown as {scriptErrors: string[]}).scriptErrors)).toEqual([]);
});

test('changed page inventories fall back safely', async ({page}) => {
  await page.route('**/0.8.0/_docs/pages.json', route => route.fulfill({contentType: 'application/json', body: '{"schema":1,"pages":{}}'}));
  await page.goto(`${site}main/api/type.html`);
  await page.getByLabel('Documentation version').selectOption('0.8.0');
  await expect(page).toHaveURL(/\/0\.8\.0\/index.html\?docs-missing=api%2Ftype.html$/);
});

test('keyboard and narrow dark layout keep version and search controls separate', async ({page}) => {
  await page.setViewportSize({width: 320, height: 640});
  await page.emulateMedia({colorScheme: 'dark'});
  await page.goto(`${site}main/index.html`);
  const selector = page.getByLabel('Documentation version');
  await expect(selector).toBeEnabled();
  await selector.focus();
  await expect(selector).toBeFocused();
  const box = await selector.boundingBox();
  const search = await page.getByLabel('Search', {exact: true}).boundingBox();
  expect(box).not.toBeNull(); expect(search).not.toBeNull();
  expect(box!.x + box!.width).toBeLessThanOrEqual(320);
  expect(box!.y + box!.height).toBeLessThanOrEqual(search!.y);
});


test('mobile code wraps between tokens without changing source text', async ({page}) => {
  await page.setViewportSize({width: 1280, height: 720});
  await page.goto(`${site}main/code-wrap.html`);
  const sample = page.locator('#wrap-sample');
  const source = await sample.textContent();
  expect(source).toContain('SVGParser::ParseSVG');
  expect(source).toContain('<img src=x>');
  for (const width of [390, 1280, 320]) {
    await page.setViewportSize({width, height: 720});
    await expect(sample).toHaveText(source!);
    expect(await sample.textContent()).toBe(source);
    await expect(page.locator('#doc-content img')).toHaveCount(0);
    if (width < 768) {
      await expect.poll(() => sample.evaluate(element => element.scrollWidth <= element.clientWidth))
        .toBe(true);
      const splitIdentifiers = await sample.evaluate(element => {
        const split: string[] = [];
        const walker = document.createTreeWalker(element, NodeFilter.SHOW_TEXT);
        while (walker.nextNode()) {
          const node = walker.currentNode;
          for (const match of node.textContent!.matchAll(/[A-Za-z_][A-Za-z_0-9]*/g)) {
            const range = document.createRange();
            range.setStart(node, match.index!);
            range.setEnd(node, match.index! + match[0].length);
            if (range.getClientRects().length > 1) split.push(match[0]);
          }
        }
        return split;
      });
      expect(splitIdentifiers).toEqual([]);
    }
  }
});

for (const width of [1401, 1600, 1920]) {
  for (const stored of [6, 150, 230, 259, 275, 335, 500]) {
    test(`the selector never covers the edge of the page outline: ${width}, outline ${stored}`, async ({page}) => {
      await page.setViewportSize({width, height: 900});
      await storeOutlineWidth(page, stored);
      await page.goto(`${site}main/outline.html`);
      await expect(page.locator('#page-nav-contents a').first()).toBeVisible();
      const selector = await boxOf(page, '.docs-version');
      const handle = await boxOf(page, '#page-nav-resize-handle');
      const outline = await boxOf(page, '#page-nav');
      expect(selector.x).toBeGreaterThan(handle.x + handle.width);
      expect(outline.x + outline.width).toBeCloseTo(width, 0);
      expect(overlaps(selector, await boxOf(page, '.github-corner svg'))).toBe(false);
      expect(overlaps(selector, await boxOf(page, '#page-nav-contents .item'))).toBe(false);
      expect(overlaps(selector, await boxOf(page, '.headertitle .title'))).toBe(false);
    });
  }

  test(`dragging the edge of the page outline stops before the selector: ${width}`, async ({page}) => {
    await page.setViewportSize({width, height: 900});
    await storeOutlineWidth(page, 500);
    await page.goto(`${site}main/outline.html`);
    await expect(page.locator('#page-nav-contents a').first()).toBeVisible();
    const handle = await boxOf(page, '#page-nav-resize-handle');
    await page.mouse.move(handle.x + 3, 400);
    await page.mouse.down();
    await page.mouse.move(width - 40, 400, {steps: 5});
    await page.mouse.up();
    const dragged = await boxOf(page, '#page-nav-resize-handle');
    expect(dragged.x).toBeGreaterThan(handle.x);
    expect((await boxOf(page, '.docs-version')).x).toBeGreaterThan(dragged.x + dragged.width);
  });
}

for (const [width, stored, store] of [
  [1600, 150, 'storage'], [1600, 230, 'storage'], [1600, 335, 'storage'], [1600, 500, 'storage'],
  [1600, 230, 'cookie'], [1600, 500, 'cookie'],
  // Wider than the window allows, for example after the window was made smaller.
  [1401, 1200, 'storage'], [1600, 1200, 'storage'], [1600, 1200, 'cookie'], [2560, 1000000000, 'storage'],
] as const) {
  test(`the content has its final place before the outline is read: ${width}, outline ${stored} in the ${store}`, async ({page}) => {
    await page.setViewportSize({width, height: 900});
    await storeOutlineWidth(page, stored, store);
    await page.goto(`${site}main/outline.html`);
    await expect(page.locator('#page-nav-contents a').first()).toBeVisible();
    const places = () => page.evaluate(() => ['.headertitle', '.contents'].map(name =>
      document.querySelector(name)!.getBoundingClientRect()).map(({x, width}) => ({x, width})));
    const complete = await places();
    const outline = await boxOf(page, '#page-nav');
    expect(outline.width).toBe(Math.max(276, Math.min(stored, width - 591)));
    // The outline before Doxygen's script has run, and the page before the browser has read it.
    await page.evaluate(() => {
      document.getElementById('container')!.removeAttribute('style');
      document.getElementById('page-nav')!.removeAttribute('style');
    });
    expect(await places()).toEqual(complete);
    expect((await boxOf(page, '#page-nav')).width).toBe(outline.width);
    await page.evaluate(() => document.getElementById('page-nav')!.remove());
    expect(await places()).toEqual(complete);
  });
}

test('the bar of a visible outline entry is centered on its text', async ({page}) => {
  await page.setViewportSize({width: 1600, height: 900});
  await page.goto(`${site}main/outline.html`);
  await expect(page.locator('#page-nav-contents a').first()).toBeVisible();
  const entries = await page.locator('#page-nav li.vis').evaluateAll(items => items.map(item => {
    const line = item.querySelector('.item')!;
    const link = line.querySelector('a')!;
    // The bar is a pseudo-element of the entry, or of its line when the entry contains others.
    const owner = [item, line].find(element => getComputedStyle(element, '::after').content !== 'none')!;
    const bar = getComputedStyle(owner, '::after');
    // The text's lines fill the link inside of its padding.
    const style = getComputedStyle(link);
    const outer = link.getBoundingClientRect();
    const text = {x: outer.x + parseFloat(style.paddingLeft), y: outer.y + parseFloat(style.paddingTop),
      height: outer.height - parseFloat(style.paddingTop) - parseFloat(style.paddingBottom)};
    const box = line.getBoundingClientRect();
    return {
      name: link.textContent, lines: Math.round(text.height / parseFloat(style.lineHeight)),
      barLeft: owner.getBoundingClientRect().x + parseFloat(bar.left),
      barCenter: owner.getBoundingClientRect().y + parseFloat(bar.top) + parseFloat(bar.height) / 2,
      textLeft: text.x, textCenter: text.y + text.height / 2, top: box.y, bottom: box.y + box.height,
      space: box.height - text.height,
    };
  }));
  expect(entries.map(({lines}) => lines)).toEqual([1, 1, 1, 2, 2, 1, 1, 1, 1]);
  for (const [index, entry] of entries.entries()) {
    expect(Math.abs(entry.barCenter - entry.textCenter), `bar of "${entry.name}"`).toBeLessThanOrEqual(1);
    expect(entry.barLeft, `bar of "${entry.name}"`).toBeCloseTo(entries[0].barLeft, 1);
    // Entries follow each other without gaps and have the same space around their text.
    if (index) expect(entry.top, entry.name!).toBeCloseTo(entries[index - 1].bottom, 1);
    expect(entry.space, entry.name!).toBeCloseTo(entries[0].space, 0);
  }
  // Each level is indented further than the one that contains it.
  const left = (name: string) => entries.find(entry => entry.name === name)!.textLeft;
  expect(left('Nested section')).toBeGreaterThan(left('Section'));
  expect(left('Deeper section')).toBeGreaterThan(left('Nested section'));
  expect(left('First member')).toBeGreaterThan(left('Member group'));
});

test('the selector stays at the right of the header without a page outline', async ({page}) => {
  for (const [name, width] of [['outline', 1280], ['no-outline', 1280], ['no-outline', 1600], ['outline', 768]] as const) {
    await page.setViewportSize({width, height: 900});
    await page.goto(`${site}main/${name}.html`);
    await expect(page.locator('#page-nav')).toBeHidden();
    const selector = await boxOf(page, '.docs-version');
    const corner = await boxOf(page, '.github-corner svg');
    const where = `${name} at ${width}`;
    expect(overlaps(selector, corner), where).toBe(false);
    expect(corner.x - (selector.x + selector.width), where).toBeLessThan(32);
    // The content fills the window up to its right edge.
    const content = await boxOf(page, '#doc-content');
    expect(content.x + content.width, where).toBeCloseTo(width, 0);
  }
});

for (const colorScheme of ['dark', 'light'] as const) {
  for (const [width, stored] of [[390, 335], [1280, 335], [1600, 335], [1600, 230], [1600, 500]]) {
    test(`a refresh moves nothing around the selector: ${colorScheme}, ${width}, outline ${stored}`, async ({page}) => {
      await page.setViewportSize({width, height: 900});
      await page.emulateMedia({colorScheme});
      if (stored !== 335) await storeOutlineWidth(page, stored);
      await page.addInitScript(() => {
        // The list is held back for longer than the script would wait on a slow machine.
        AbortSignal.timeout = () => new AbortController().signal;
        const shifts: string[] = [];
        Object.assign(window, {selectorShifts: shifts});
        new PerformanceObserver(list => {
          for (const entry of list.getEntries() as (PerformanceEntry & {sources: {node?: Node}[]})[]) {
            for (const {node} of entry.sources) {
              const element = node instanceof Element ? node : node?.parentElement;
              if (element?.closest('.docs-version, #page-nav, #projectname')) shifts.push(element.outerHTML.slice(0, 80));
            }
          }
        }).observe({type: 'layout-shift', buffered: true});
      });
      // The list arrives only after the page was looked at.
      const release = await holdVersionList(page);
      await page.goto(`${site}main/outline.html`);
      const select = page.locator('#docs-version-select');
      await expect(select).toBeDisabled();
      // Doxygen's script has set up the layout when it has filled the outline.
      await expect(page.locator('#page-nav-contents a').first()).toBeAttached();
      const visible = () => page.locator('.docs-version').evaluate(root => [root, ...root.querySelectorAll('*')]
        .map(element => ({name: element.id || element.className || element.tagName, box: element.getBoundingClientRect().toJSON()}))
        .filter(({box}) => box.width && box.height));
      const before = await visible();
      const imageBefore = await fullScreenshot(page);
      release();
      await expect(select).toBeEnabled();
      expect(await visible()).toEqual(before);
      await expect(page.locator('.docs-version-links')).toBeHidden();
      expect(await page.evaluate(() => (window as unknown as {selectorShifts: string[]}).selectorShifts)).toEqual([]);
      expect((await fullScreenshot(page)).equals(imageBefore), 'same picture').toBe(true);
    });
  }
}
