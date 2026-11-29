"""Exercise the USB panel HTTP handler without binding a TCP port or a device."""
from contextlib import redirect_stderr, redirect_stdout
import importlib.util
import io
from pathlib import Path
from types import SimpleNamespace
import unittest


ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location('usb_panel_server', ROOT / 'tools/usb_panel/serve.py')
panel = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(panel)


class BrokenOutput:
    def write(self, value):
        raise BrokenPipeError('synthetic detached terminal')

    def flush(self):
        raise BrokenPipeError('synthetic detached terminal')


class RequestSocket:
    def __init__(self, request):
        self.request = request
        self.response = io.BytesIO()

    def makefile(self, mode, *args):
        return io.BytesIO(self.request)

    def sendall(self, value):
        self.response.write(value)


class UsbPanelServerTests(unittest.TestCase):
    def request(self, method='GET', path='/'):
        socket = RequestSocket(f'{method} {path} HTTP/1.0\r\nHost: localhost\r\n\r\n'.encode())
        server = SimpleNamespace(server_name='localhost', server_port=8765)
        with redirect_stderr(BrokenOutput()):
            panel.PanelRequestHandler(socket, ('127.0.0.1', 1234), server, directory=str(panel.WEB_ROOT))
        return socket.response.getvalue()

    def test_get_survives_closed_logging_pipe_and_preserves_usb_entry(self):
        response = self.request()
        self.assertTrue(response.startswith(b'HTTP/1.0 200 OK\r\n'))
        self.assertIn(b'id="usb-transport"', response)
        self.assertIn(b'id="monitor-enroll-button"', response)

    def test_head_survives_closed_logging_pipe_without_sending_page_body(self):
        response = self.request('HEAD')
        headers, body = response.split(b'\r\n\r\n', 1)
        self.assertIn(b'200 OK', headers)
        self.assertEqual(body, b'')

    def test_serves_current_script_from_explicit_root_without_chdir(self):
        response = self.request(path='/app.js')
        self.assertIn(b'200 OK', response)
        self.assertIn(b'navigator.serial', response)
        self.assertIn(b'legacy_credentials_cleared', response)
        self.assertNotIn(b'HTTP/1.0 200 OK', self.request(path='/../serve.py'))

    def test_startup_announcement_survives_closed_stdout(self):
        with redirect_stdout(BrokenOutput()):
            panel.announce('synthetic preview ready')


if __name__ == '__main__':
    unittest.main()
