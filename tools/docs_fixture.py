"""Build the real composer output used by the selector browser tests."""
import argparse
import html
import io
from pathlib import Path
import re
import tarfile
import tempfile
from tools import docs_site as site
from tools import repository_identity

# The browser tests read this path from the fixture. It does not depend on the environment.
BASE = repository_identity.site_base({})

SUPPORT = Path(__file__).parent / "support"
THEME = Path(__file__).parent.parent / "third_party/doxygen-awesome-css"
# The extra stylesheets of the Doxyfile, in its order.
STYLES = (THEME / "doxygen-awesome.css", THEME / "doxygen-awesome-sidebar-only.css",
          THEME / "doxygen-awesome-sidebar-only-darkmode-toggle.css", SUPPORT / "doxygen_css.css")
# Rules for the page layout and its outline in the stylesheets that Doxygen 1.15.0 generates.
NAVTREE_CSS = """
body { margin: 0px; }
#doc-content { overflow:auto; display:block; padding:0px; margin:0px; }
#side-nav { padding:0 6px 0 0; margin: 0px; display:block; position: absolute; left: 0px; overflow : hidden; }
#container { display: grid; grid-template-columns: auto auto; overflow: hidden; }
#page-nav { background: #101826; display: block; width: 250px; box-sizing: content-box;
  position: relative; border-left: 1px solid #212F4B; }
#page-nav-tree { display: inline-block; }
#page-nav-resize-handle { transition: opacity 0.5s ease; background-color: #283A5D; opacity:0;
  cursor:col-resize; height:100%; right:0; top:0; width:6px; position: relative; z-index: 1; user-select: none; }
#page-nav-contents { padding: 0; margin: 0; display: block; top: 0; left: 0; height: 100%; width: 100%;
  position: absolute; overflow: auto; scrollbar-width: thin; }
ul.page-outline { margin: 0 4px 4px 6px; }
ul.page-outline, ul.page-outline ul { text-indent: 0; list-style: none outside none; padding: 0 0 0 4px; }
ul.page-outline div.item { font: 12px 'Lucida Grande',Geneva,Helvetica,Arial,sans-serif; line-height: 22px; }
ul.page-outline li { white-space: nowrap; }
.arrow { user-select: none; cursor: pointer; font-size: 80%; display: inline-block; width: 16px; height: 14px; }
span.arrowhead { position: relative; padding: 0; margin: 0 0 0 2px; display: inline-block; width: 5px; height: 5px;
  border-right: 2px solid #4665A2; border-bottom: 2px solid #4665A2; transform: rotate(-45deg); }
span.arrowhead.opened { transform: rotate(45deg); }
"""
# What Doxygen's navtree.js does to this layout at load and while the handle is dragged.
NAVTREE_JS = """
document.addEventListener("DOMContentLoaded", async () => {
  // On a real page the scripts before this one take longer than the first paint.
  await new Promise(done => requestAnimationFrame(() => requestAnimationFrame(() => setTimeout(done, 50))));
  const outline = document.getElementById("page-nav"), container = document.getElementById("container");
  document.getElementById("doc-content").style.height = innerHeight - 31 + "px";
  if (!outline) { container.style.gridTemplateColumns = "auto"; return; }
  // The text keeps 335px beside the side navigation.
  const resize = wanted => {
    const width = Math.max(6, Math.min(wanted, container.offsetWidth - 256 - 335));
    container.style.gridTemplateColumns = "auto " + width + "px";
    outline.style.width = width - 1 + "px";
  };
  // cookie.js uses the storage only in browsers that have `window.chrome`.
  const cookie = document.cookie.split("; ").find(item => item.startsWith("doxygen_pagenav="));
  const stored = window.chrome ? localStorage.getItem("doxygen_pagenav") : cookie?.split("=")[1];
  resize(parseInt(stored || 335));
  const entry = (level, text, arrow, members = "") => '<li class="vis"><div class="item"><span class="arrow" style="padding-left:' +
    16 * level + 'px;">' + (arrow ? '<span class="arrowhead opened"></span>' : "") +
    '</span><a href="#section">' + text + "</a></div>" + members + "</li>";
  document.getElementById("page-nav-contents").innerHTML = '<ul class="page-outline">' +
    entry(0, "Section", true) + entry(1, "Nested section", true) + entry(2, "Deeper section", false) +
    entry(1, "A nested section with a title that needs a second line in the page outline", false) +
    entry(0, "A section with a title that needs a second line in the outline as well", false) +
    entry(1, "Member group", true, "<ul>" + entry(2, "First member", false) + entry(2, "Second member", false) + "</ul>") +
    entry(0, "Last section", false) + "</ul>";
  document.getElementById("page-nav-resize-handle").addEventListener("mousedown", () => {
    const move = event => resize(container.offsetWidth - event.clientX + 3);
    document.addEventListener("mousemove", move);
    document.addEventListener("mouseup", () => document.removeEventListener("mousemove", move), {once: true});
  });
});
"""


def themed_page(version: str, outline: bool) -> str:
    """Return a page with the site's own header template and the layout that Doxygen puts below it."""
    header = (SUPPORT / "doxygen_header.html").read_text(encoding="utf-8").split("<body>", 1)[1]
    for block in ("FULL_SIDEBAR", "!PROJECT_NAME", "DISABLE_INDEX"):
        header = re.sub("<!--BEGIN " + block + "-->.*?<!--END " + block + "-->", "", header, flags=re.S)
    for name, value in (("$relpath^$projectlogo", "donner_icon.svg"), ("$logosize", ""),
                        ("$projectnumber", version), ("$projectname", "Donner SVG"),
                        ("$projectbrief", "SVG editor and embeddable C++20 engine.")):
        header = header.replace(name, value)
    dark = ("document.documentElement.classList.add(matchMedia('(prefers-color-scheme: dark)').matches"
            " ? 'dark-mode' : 'light-mode');")
    return ("<!DOCTYPE html><html><head><title>Donner docs</title>"
            '<meta name="viewport" content="width=device-width, initial-scale=1" />'
            '<link rel="stylesheet" href="theme.css" /><script>' + dark + NAVTREE_JS + "</script></head><body>"
            + header + '<div id="main-nav"></div></div><div id="side-nav"><div id="nav-tree"></div></div>'
            '<div id="container"><div id="doc-content"><div><div class="header"><div class="headertitle">'
            '<div class="title">Getting Started</div></div></div><div class="contents">'
            '<h1 id="section">Section</h1>' + "<p>Text of the page.</p>" * 60 + "</div></div></div>"
            + ('<div id="page-nav" class="page-nav-panel"><div id="page-nav-resize-handle"></div>'
               '<div id="page-nav-tree"><div id="page-nav-contents"></div></div></div>' if outline else "")
            + "</div></body></html>")


def source(root: Path, channel: str, themed: bool = False) -> tuple[Path, dict]:
    """Return a version's Pages archive, for browser tests with pages in the site's own theme."""
    version = "0.8.0" if channel == "release" else "0.9.0-pre"
    header = ('<!doctype html><html><head><title>Donner docs</title></head><body>'
              '<div id="top"><div id="projectname">Donner SVG '
              '<span id="projectnumber">' + version + '</span></div>'
              '<input aria-label="Search" /></div>')
    files = {"index.html": header + '<h1 id="intro">Introduction</h1></body></html>',
             "api/type.html": header + '<h1 id="member">API type</h1>'
             + ('<h2 id="new-section">Development section</h2>' if channel == "main" else '')
             + '</body></html>',
             "docs-build.json": site.canonical({"source_commit": "a" * 40,
                 "source_run_id": 123, "source_attempt": 1}).decode()}
    code = 'donner::svg::parser::SVGParser::ParseSVG(svgContents, disabled); // <img src=x>'
    files["code-wrap.html"] = (header + '<div id="doc-content"><pre class="fragment" '
                               'id="wrap-sample"><code>' + html.escape(code)
                               + '</code></pre></div></body></html>')
    if themed:
        styles = [style.read_text(encoding="utf-8") for style in STYLES]
        files["theme.css"] = NAVTREE_CSS + "".join(styles)
        files["outline.html"] = themed_page(version, outline=True)
        files["no-outline.html"] = themed_page(version, outline=False)
    if channel == "main":
        files["main-only.html"] = header + '<h1>Development only</h1></body></html>'
    archive = root / (channel + ".tar")
    with tarfile.open(archive, "w:") as tar:
        for name, value in files.items():
            data = value.encode()
            info = tarfile.TarInfo(name)
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
    return archive, {"version": version, "source_commit": "a" * 40, "run_id": 123, "attempt": 1,
                     "archive_sha256": site.bcr_source.digest(archive)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        site.compose({"0.8.0": source(root, "release", themed=True),
                      "main": source(root, "main", themed=True)}, "0.8.0", root / "site", base=BASE)
        values = {name: (root / "site" / name).read_text() for name in site.inventory(root / "site")}
        args.output.write_bytes(site.canonical({"base": BASE, "files": values}))


if __name__ == "__main__":
    main()
