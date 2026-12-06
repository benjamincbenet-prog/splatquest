#!/usr/bin/env python3
"""Bundle SplatQuest into one offline HTML file (dist/splatquest.html).

Every module is inlined as a data: URL in the import map, so the page needs
no server: copy it to the Quest and open it in Quest Browser from file://.
"""
import base64
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def data_url(path: Path) -> str:
    # data: URLs can't resolve relative imports, so route three's core through the import map.
    src = path.read_text().replace("from './three.core.js'", "from 'three/core'")
    return "data:text/javascript;base64," + base64.b64encode(src.encode()).decode()


def main():
    html = (ROOT / "index.html").read_text()
    css = (ROOT / "style.css").read_text()
    imports = {
        "three": data_url(ROOT / "vendor/three.module.js"),
        "three/core": data_url(ROOT / "vendor/three.core.js"),
        "three/addons/postprocessing/Pass.js": data_url(ROOT / "vendor/addons/postprocessing/Pass.js"),
        "@sparkjsdev/spark": data_url(ROOT / "vendor/spark.module.js"),
        "trystero": data_url(ROOT / "vendor/trystero-nostr.mjs"),
        # main.js is inlined into the page, so its relative imports resolve against the page URL.
        "./avatar.js": data_url(ROOT / "avatar.js"),
        "./together.js": data_url(ROOT / "together.js"),
        "./relay-together.js": data_url(ROOT / "relay-together.js"),
    }
    import_map = "{\n  \"imports\": {\n" + ",\n".join(
        f"    \"{k}\": \"{v}\"" for k, v in imports.items()) + "\n  }\n}"
    html = re.sub(r'<script type="importmap">.*?</script>',
                  lambda _: f'<script type="importmap">\n{import_map}\n</script>', html, flags=re.S)
    html = html.replace('<link rel="stylesheet" href="style.css">', f"<style>\n{css}</style>")
    html = html.replace('<link rel="manifest" href="manifest.webmanifest">\n', "")
    main_js = (ROOT / "main.js").read_text()
    html = html.replace('<script type="module" src="main.js"></script>',
                        f'<script type="module">\n{main_js}</script>')
    out = ROOT / "dist/splatquest.html"
    out.parent.mkdir(exist_ok=True)
    out.write_text(html)
    print(f"{out} ({out.stat().st_size / 1e6:.1f} MB)")


if __name__ == "__main__":
    main()
