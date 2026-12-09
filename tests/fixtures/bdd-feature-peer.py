"""The server that the hooks of tests/test_bdd_feature_hooks.py start: a counter over HTTP on a free port.

GET /hit adds one, GET /reset sets zero, and every answer is the count. It logs "start PORT PID" to a file of its own,
the argument followed by "-PID": two peers that append to one file can overwrite each other on Windows, where an
append seeks to the end and then writes. It stops when it is killed.
"""
import http.server
import os
import socketserver
import sys

count = 0


class Counter(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        global count
        if self.path == "/hit":
            count += 1
        elif self.path == "/reset":
            count = 0
        body = str(count).encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


class Server(http.server.HTTPServer):
    def server_bind(self):
        # HTTPServer.server_bind looks the host up with socket.getfqdn, which takes about 35 s on the macOS runners.
        socketserver.TCPServer.server_bind(self)
        self.server_name, self.server_port = self.server_address[:2]


server = Server(("127.0.0.1", 0), Counter)
with open("%s-%d" % (sys.argv[1], os.getpid()), "x") as log:
    log.write("start %d %d\n" % (server.server_address[1], os.getpid()))
print(server.server_address[1], flush=True)
server.serve_forever()
