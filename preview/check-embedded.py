#!/usr/bin/env python3
"""Check that the standalone fleet preview matches the demo's embedded copy."""

from html.parser import HTMLParser
from pathlib import Path


class Demo(HTMLParser):
    def __init__(self):
        super().__init__()
        self.embedded_pages = []

    def handle_starttag(self, tag, attributes):
        attributes = dict(attributes)
        if tag == "iframe" and attributes.get("id") == "codex-visualization":
            self.embedded_pages.append(attributes.get("data-srcdoc", ""))


def main():
    directory = Path(__file__).parent
    source = (directory / "fleet-display.html").read_text(encoding="utf-8").strip()
    parser = Demo()
    parser.feed((directory / "esp32-monitor-demo.html").read_text(encoding="utf-8"))
    parser.close()
    if len(parser.embedded_pages) != 1 or parser.embedded_pages[0].count(source) != 1:
        raise SystemExit(
            "The demo iframe must contain exactly one current copy of fleet-display.html. "
            "Update data-srcdoc with the HTML-escaped preview."
        )


if __name__ == "__main__":
    main()
