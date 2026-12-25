"""Loopback-only roster transport for the Windows plugin running under Wine."""

import argparse
import hmac
import json
import re
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import pymysql

from store import Conflict, Store


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("config", type=Path)
    parser.add_argument("--seed", type=Path)
    args = parser.parse_args()
    cfg = json.loads(args.config.read_text())
    store = Store(cfg["database"])
    if args.seed:
        seed = json.loads(args.seed.read_text())
        if seed["map"] not in cfg["tokens"]:
            raise ValueError("unknown map")
        print(store.seed(seed["map"], seed["local_id"], seed["roster"]))
        return

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            # Status and errors are logged without player identifiers or request bodies.
            return

        def reply(self, status, value):
            body = json.dumps(value).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self):
            route = re.fullmatch(r"/v1/([a-z][a-z0-9_-]{0,47})/(snapshot|seed|reserve|bind|commit|release|ownership)", self.path)
            if not route:
                return self.reply(404, {"error": "unknown route"})
            map_id, action = route.groups()
            token = cfg["tokens"].get(map_id)
            supplied = self.headers.get("Authorization", "")
            if not token or not hmac.compare_digest(f"Bearer {token}", supplied):
                return self.reply(403, {"error": "not authorized"})
            try:
                size = int(self.headers.get("Content-Length", "0"))
                if not 0 < size <= 512_000:
                    raise ValueError("invalid request size")
                payload = json.loads(self.rfile.read(size))
                if action == "snapshot":
                    result = {"protocol": 2, "tribes": store.snapshot(map_id)}
                elif action == "seed":
                    result = {"tribe": store.seed(map_id, payload["local_id"], payload["roster"], payload.get("event"))}
                elif action == "reserve":
                    result = {"reservation": store.reserve(map_id, payload["tribe"], payload["account"], payload.get("reservation"))}
                elif action == "bind":
                    store.bind(map_id, payload["tribe"], payload["local_id"], payload.get("reservation"))
                    result = {}
                elif action == "release":
                    store.release(map_id, payload["tribe"], payload.get("reservation"))
                    result = {}
                elif action == "ownership":
                    store.report_ownership(map_id, payload["tribe"], payload["local_id"], payload["settings"])
                    result = {}
                else:
                    result = {"revision": store.commit(map_id, payload["tribe"], payload["revision"],
                                                       payload["roster"], payload["actor"], payload["event"],
                                                       payload.get("rebase", False), payload.get("local_id"))}
                return self.reply(200, result)
            except (KeyError, ValueError, TypeError):
                return self.reply(400, {"error": "invalid request data"})
            except (Conflict, pymysql.err.IntegrityError):
                return self.reply(409, {"error": "roster or local binding conflict"})
            except pymysql.MySQLError:
                return self.reply(503, {"error": "roster database unavailable"})

    with ThreadingHTTPServer(("127.0.0.1", cfg["port"]), Handler) as server:
        server.serve_forever()


if __name__ == "__main__":
    main()
