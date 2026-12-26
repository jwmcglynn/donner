/* Version navigation uses only the verified inventory of this deployed site. */
(() => {
  "use strict";
  const script = document.querySelector("script[data-docs-current]");
  const select = document.getElementById("docs-version-select");
  if (!script || !select) return;
  const showLinks = () => select.closest(".docs-version")?.classList.add("docs-version-failed");
  const base = new URL(script.dataset.docsBase, location.origin);
  if (base.origin !== location.origin || !/^\/(?:[A-Za-z0-9_-]+\/)*$/.test(base.pathname)) {
    showLinks();
    return;
  }
  const safePage = value => typeof value === "string" && value.length < 4096 &&
    !/[\\\s%?#:]/.test(value) && !value.startsWith("/") &&
    value.split("/").every(part => part && part !== "." && part !== "..") &&
    Array.from(value).every(character => character.charCodeAt(0) >= 32 && character.charCodeAt(0) !== 127);
  const mobileCode = matchMedia("(max-width: 767px)");
  let codeWrapped = false;
  function wrapCodeTokens() {
    if (!mobileCode.matches || codeWrapped) return;
    codeWrapped = true;
    const selector = "#doc-content .fragment";
    const nodes = [];
    for (const element of document.querySelectorAll(selector)) {
      if (element.parentElement.closest(selector)) continue;
      const walker = document.createTreeWalker(element, NodeFilter.SHOW_TEXT);
      while (walker.nextNode()) {
        if (!walker.currentNode.parentElement.closest("script, style, textarea, svg, math")) {
          nodes.push(walker.currentNode);
        }
      }
    }
    for (const node of nodes) {
      const text = node.data;
      const punctuation = /::|->\*?|<=>|<<=?|>>=?|[<>]=?|\/\/|\/=?|[(),;:\[\]{}]|\.(?=[A-Za-z_])/g;
      const fragment = document.createDocumentFragment();
      let offset = 0;
      for (const match of text.matchAll(punctuation)) {
        const end = match.index + match[0].length;
        fragment.append(document.createTextNode(text.slice(offset, end)));
        const opportunity = document.createElement("wbr");
        opportunity.className = "docs-code-break";
        fragment.append(opportunity);
        offset = end;
      }
      if (offset) {
        fragment.append(document.createTextNode(text.slice(offset)));
        node.replaceWith(fragment);
      }
    }
  }
  wrapCodeTokens();
  mobileCode.addEventListener("change", wrapCodeTokens);
  const hex = bytes => Array.from(new Uint8Array(bytes), byte => byte.toString(16).padStart(2, "0")).join("");
  const sha = text => crypto.subtle.digest("SHA-256", new TextEncoder().encode(text)).then(hex);
  async function read(path, limit, expected, timeout) {
    const url = new URL(path, base);
    if (url.origin !== base.origin || !url.pathname.startsWith(base.pathname)) throw new Error("Invalid docs URL");
    const signal = timeout ? AbortSignal.timeout(timeout) : undefined;
    const response = await fetch(url, {cache: "no-store", redirect: "error", signal});
    if (!response.ok || !response.body) throw new Error("Docs inventory unavailable");
    const reader = response.body.getReader();
    const parts = [];
    let size = 0;
    while (true) {
      const {done, value} = await reader.read();
      if (done) break;
      size += value.length;
      if (size > limit) { await reader.cancel(); throw new Error("Docs inventory too large"); }
      parts.push(value);
    }
    const bytes = new Uint8Array(size);
    let offset = 0;
    for (const part of parts) { bytes.set(part, offset); offset += part.length; }
    if (expected && hex(await crypto.subtle.digest("SHA-256", bytes)) !== expected) throw new Error("Docs inventory changed");
    return JSON.parse(new TextDecoder("utf-8", {fatal: true}).decode(bytes));
  }
  function notice(text) {
    const element = document.createElement("div");
    element.className = "docs-version-notice";
    element.setAttribute("role", "status");
    element.append(document.createTextNode(text));
    const close = document.createElement("button");
    close.type = "button";
    close.textContent = "Dismiss";
    close.addEventListener("click", () => element.remove());
    element.append(close);
    document.getElementById("top")?.after(element);
  }
  const parameters = new URLSearchParams(location.search);
  if (parameters.has("docs-missing")) {
    const missing = parameters.get("docs-missing");
    if (safePage(missing)) notice("This page is unavailable in this version: " + missing);
  } else if (parameters.has("docs-anchor-missing")) {
    notice("The selected version does not contain the section you were viewing.");
  }
  read("_docs/versions.json", 65536, undefined, 10000).then(manifest => {
    const keys = Object.keys(manifest.versions || {});
    if (manifest.schema !== 1 || keys.length < 2 || keys.length > 32 || !keys.includes("main") ||
        !keys.includes(manifest.stable) || keys.some(key => key !== "main" && !/^\d+\.\d+\.\d+$/.test(key)) ||
        keys.some(key => !/^[0-9a-f]{64}$/.test(manifest.versions[key]?.pages_sha256 || ""))) {
      throw new Error("Invalid docs inventory");
    }
    const available = new Set(keys);
    if (!available.has(script.dataset.docsCurrent) ||
        Array.from(select.options).some(option => !available.has(option.value))) {
      throw new Error("Docs inventory does not match this page");
    }
    select.disabled = false;
    select.addEventListener("change", async () => {
      const target = select.value;
      if (!available.has(target)) return;
      select.disabled = true;
      let page = script.dataset.docsPage;
      const destination = new URL(target + "/index.html", base);
      try {
        if (!safePage(page)) throw new Error("Invalid page");
        const pages = await read(target + "/_docs/pages.json", 8 * 1024 * 1024, manifest.versions[target].pages_sha256);
        if (pages.schema !== 1 || !Object.hasOwn(pages.pages || {}, page)) {
          destination.searchParams.set("docs-missing", page);
        } else {
          const record = pages.pages[page];
          const anchorFile = "_docs/anchors/" + await sha(page) + ".json";
          if (record.anchors !== anchorFile || !/^[0-9a-f]{64}$/.test(record.sha256 || "")) throw new Error("Invalid anchor path");
          destination.pathname = base.pathname + target + "/" + page;
          if (location.hash) {
            const anchors = await read(target + "/" + anchorFile, 1024 * 1024, record.sha256);
            if (Array.isArray(anchors.anchors) && anchors.anchors.includes(decodeURIComponent(location.hash.slice(1)))) {
              destination.hash = location.hash;
            } else destination.searchParams.set("docs-anchor-missing", "1");
          }
        }
      } catch {
        destination.pathname = base.pathname + target + "/index.html";
        destination.searchParams.set("docs-missing", safePage(page) ? page : "index.html");
      }
      location.assign(destination.href);
    });
  }).catch(showLinks);
})();
