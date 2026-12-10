#!/usr/bin/env python3
"""Сборка единого автономного HTML-файла с документацией WaterSysPro.

Результат (по умолчанию docs/WatersysPro_Docs.html) открывается двойным
кликом из file:// без backend: весь markdown встроен прямо в JS, а локальные
изображения (например SVG-схемы) встроены как data URI. Сетевые запросы не
выполняются, поэтому просмотр работает полностью офлайн.

Источник списка документов — docs/app/docs.manifest.json (тот же файл,
который использует онлайн-viewer docs/app/index.html).

Использование:
    python scripts/build_docs_offline.py
    python scripts/build_docs_offline.py --output docs/WatersysPro_Docs.html
"""
from __future__ import annotations

import argparse
import base64
import json
import re
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
APP_DIR = REPO_ROOT / "docs" / "app"
TEMPLATE_FILE = APP_DIR / "index.html"
MANIFEST_FILE = APP_DIR / "docs.manifest.json"
DEFAULT_OUTPUT = REPO_ROOT / "docs" / "WatersysPro_Docs.html"

START_MARKER = "// __OFFLINE_DATA_START__"
END_MARKER = "// __OFFLINE_DATA_END__"

IMAGE_MIME = {
    ".svg": "image/svg+xml",
    ".png": "image/png",
    ".jpg": "image/jpeg",
    ".jpeg": "image/jpeg",
    ".gif": "image/gif",
    ".webp": "image/webp",
    ".bmp": "image/bmp",
    ".ico": "image/x-icon",
}

# ![alt](src) — встроенные изображения
IMG_RE = re.compile(r"!\[[^\]]*\]\(([^)\s]+)")
# [text](href) — обычные ссылки (не изображения)
LINK_RE = re.compile(r"(?<!\!)\[[^\]]+\]\(([^)\s]+)")


def normalize_path(p: str) -> str:
    """Нормализует путь: '..', '.', смешанные слэши."""
    parts = p.replace("\\", "/").split("/")
    stack: list[str] = []
    for part in parts:
        if part in ("", "."):
            continue
        if part == "..":
            if stack:
                stack.pop()
            continue
        stack.append(part)
    return "/".join(stack)


def dir_of(p: str) -> str:
    """Возвращает каталог пути со завершающим слэшем."""
    return p.rsplit("/", 1)[0] + "/" if "/" in p else ""


def js_dumps(obj) -> str:
    """JSON, безопасный для встраивания внутрь <script>."""
    s = json.dumps(obj, ensure_ascii=False)
    s = s.replace("</", "<\\/")
    s = s.replace("\u2028", "\\u2028").replace("\u2029", "\\u2029")
    return s


def data_uri(path: Path) -> str:
    mime = IMAGE_MIME.get(path.suffix.lower(), "application/octet-stream")
    raw = path.read_bytes()
    return f"data:{mime};base64," + base64.b64encode(raw).decode("ascii")


def collect_assets(manifest: list, contents: dict) -> dict:
    """Находит локальные изображения, на которые ссылаются документы, и
    возвращает словарь {repo-relative-path: data-uri}."""
    assets: dict[str, str] = {}
    for doc in manifest:
        rel_doc = normalize_path(doc["path"])
        base_dir = dir_of(rel_doc)
        text = contents[doc["id"]]
        refs = IMG_RE.findall(text) + LINK_RE.findall(text)
        for ref in refs:
            if ref.startswith(("http://", "https://", "data:", "mailto:", "#")):
                continue
            ref = ref.split("#", 1)[0]
            ref = re.sub(r":\d+$", "", ref)
            if not ref:
                continue
            rel = normalize_path(base_dir + ref)
            if rel in assets:
                continue
            if Path(rel).suffix.lower() not in IMAGE_MIME:
                continue
            abs_path = REPO_ROOT / rel
            if not abs_path.is_file():
                print(f"  ! пропущено (нет файла): {rel}")
                continue
            assets[rel] = data_uri(abs_path)
            print(f"  + встроено: {rel} ({abs_path.stat().st_size} байт)")
    return assets


def main() -> int:
    parser = argparse.ArgumentParser(description="Сборка автономного HTML с документацией WaterSysPro")
    parser.add_argument("--output", "-o", default=str(DEFAULT_OUTPUT), help="куда записать HTML")
    parser.add_argument("--manifest", default=str(MANIFEST_FILE), help="путь к манифесту документов")
    parser.add_argument("--template", default=str(TEMPLATE_FILE), help="путь к шаблону viewer (index.html)")
    args = parser.parse_args()

    manifest_path = Path(args.manifest)
    template_path = Path(args.template)
    output_path = Path(args.output)

    if not manifest_path.is_file():
        print(f"ОШИБКА: не найден манифест {manifest_path}", file=sys.stderr)
        return 1
    if not template_path.is_file():
        print(f"ОШИБКА: не найден шаблон {template_path}", file=sys.stderr)
        return 1

    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))

    contents: dict[str, str] = {}
    print("Чтение документов:")
    for doc in manifest:
        rel = normalize_path(doc["path"])
        abs_path = REPO_ROOT / rel
        if not abs_path.is_file():
            print(f"  ! документ отсутствует: {rel}", file=sys.stderr)
            return 2
        contents[doc["id"]] = abs_path.read_text(encoding="utf-8")
        print(f"  + {rel}")

    print("Встраивание локальных изображений:")
    assets = collect_assets(manifest, contents)
    if not assets:
        print("  (локальных изображений не найдено)")

    template = template_path.read_text(encoding="utf-8")
    if START_MARKER not in template or END_MARKER not in template:
        print("ОШИБКА: в шаблоне нет маркеров offline-данных "
              f"({START_MARKER} / {END_MARKER})", file=sys.stderr)
        return 3

    payload = (
        f"    {START_MARKER}\n"
        "    EMBEDDED_MODE = true;\n"
        "    DOCS = " + js_dumps(manifest) + ";\n"
        "    EMBEDDED_CONTENT = " + js_dumps(contents) + ";\n"
        "    EMBEDDED_ASSETS = " + js_dumps(assets) + ";\n"
        f"    {END_MARKER}"
    )

    pattern = re.compile(
        re.escape(START_MARKER) + r".*?" + re.escape(END_MARKER), re.DOTALL
    )
    if not pattern.search(template):
        print("ОШИБКА: не удалось найти блок offline-данных в шаблоне", file=sys.stderr)
        return 4

    new_html = pattern.sub(lambda _m: payload, template, count=1)

    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_text(new_html, encoding="utf-8")

    size_kb = output_path.stat().st_size / 1024
    print()
    print(f"Готово: {output_path}")
    print(f"Документов: {len(manifest)}, встроенных изображений: {len(assets)}, размер: {size_kb:.1f} КБ")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
