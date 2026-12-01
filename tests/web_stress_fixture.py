"""Browser performance fixture with synthetic history; no model or device actions."""
import argparse
from pathlib import Path

import web_fixture as fixture


class MeasuredHandler(fixture.Handler):
    def do_GET(self):
        if fixture.urlsplit(self.path).path != "/":
            return super().do_GET()
        measurement = Path(__file__).with_name("web_measure.js").read_text(encoding="utf-8")
        content = (fixture.ROOT / "index.html").read_text(encoding="utf-8")
        content = content.replace("</head>", "<script>" + measurement + "</script></head>").encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(content)))
        self.end_headers()
        self.wfile.write(content)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=8093)
    parser.add_argument("--web-root", type=Path, default=fixture.ROOT,
                        help="Compare current assets with a saved source baseline")
    parser.add_argument("--messages", type=int, default=600)
    parser.add_argument("--auth", action="store_true")
    args = parser.parse_args()
    if not 1 <= args.messages <= 2000:
        parser.error("--messages must be between 1 and 2000")
    fixture.ROOT = args.web_root.resolve()
    for name in ("index.html", "app.js", "style.css"):
        if not (fixture.ROOT / name).is_file():
            parser.error("Missing frontend asset: " + name)
    fixture.AUTH = args.auth
    fixture.threads[:0] = [
        {"id": "stress-history", "title": "性能测试：长历史（合成数据）"},
        {"id": "stress-parser", "title": "性能测试：未闭合 Markdown（合成数据）"},
    ]
    fixture.history["stress-history"] = [
        {"type": "agent_message", "text": "## 测试消息 %d\n\n" % (i + 1) + fixture.MARKDOWN}
        for i in range(args.messages)
    ]
    fixture.history["stress-parser"] = [
        {"type": "agent_message", "text": "[" * 65536},
        {"type": "agent_message", "text": "**b** " * 6000},
    ]
    print("Synthetic browser fixture: http://127.0.0.1:%d/" % args.port, flush=True)
    with fixture.ThreadingHTTPServer(("127.0.0.1", args.port), MeasuredHandler) as server:
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
