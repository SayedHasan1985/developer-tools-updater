"""Stands in for the GitHub API: serves <dir>/<name> at the path the updater asks for."""
import http.server, os, re, sys
class H(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        m = re.fullmatch(r"/repos/SayedHasan1985/developer-tools-updater/contents/release/([A-Za-z.]+)\?ref=main", self.path)
        p = m and os.path.join(sys.argv[1], m.group(1))
        ok = p and os.path.isfile(p) and "vnd.github.raw" in self.headers.get("Accept", "")
        data = open(p, "rb").read() if ok else b"{}"
        self.send_response(200 if ok else 404); self.send_header("Content-Length", str(len(data))); self.end_headers()
        self.wfile.write(data)
    def log_message(self, *a): pass
http.server.ThreadingHTTPServer(("127.0.0.1", 8931), H).serve_forever()
