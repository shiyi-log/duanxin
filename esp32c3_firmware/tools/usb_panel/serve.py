from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import argparse
from functools import partial


WEB_ROOT = Path(__file__).resolve().parent / "static"


class LocalhostOnlyServer(ThreadingHTTPServer):
    allow_reuse_address = True


class PanelRequestHandler(SimpleHTTPRequestHandler):
    def log_message(self, format, *args):
        # A detached preview can lose its stderr pipe. Request logging happens
        # before send_response() writes the status line, so a BrokenPipeError
        # here would otherwise turn every GET/HEAD into an empty HTTP response.
        try:
            super().log_message(format, *args)
        except (OSError, ValueError):
            pass


def announce(message):
    try:
        print(message, flush=True)
    except (OSError, ValueError):
        # Losing a terminal must not disable local USB maintenance.
        pass


def main():
    parser = argparse.ArgumentParser(description="Serve the local WebSerial maintenance panel")
    parser.add_argument("--port", type=int, default=8765)
    args = parser.parse_args()
    handler = partial(PanelRequestHandler, directory=str(WEB_ROOT))
    server = LocalhostOnlyServer(("127.0.0.1", args.port), handler)
    announce(f"USB panel ready: http://127.0.0.1:{server.server_port}/")
    announce("Press Ctrl+C to stop.")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
