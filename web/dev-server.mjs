import { serveEpisodes } from "./episodes.mjs";
import fs from "node:fs";
import http from "node:http";
import net from "node:net";
import path from "node:path";
import { fileURLToPath } from "node:url";

const PUBLIC_DIR = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "public");
const MIME_TYPES = {
  ".html": "text/html; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".js": "text/javascript; charset=utf-8",
  ".json": "application/json; charset=utf-8",
};

function safePublicPath(urlPath) {
  const clean = urlPath.split("?")[0];
  if (clean === "/" || clean === "/r" || clean.startsWith("/r/")) {
    return path.join(PUBLIC_DIR, "index.html");
  }
  const rel = path.normalize(clean).replace(/^(\.\.[/\\])+/, "");
  const full = path.resolve(PUBLIC_DIR, `.${rel.startsWith("/") ? rel : `/${rel}`}`);
  if (!full.startsWith(PUBLIC_DIR + path.sep)) {
    return null;
  }
  return full;
}

export function startProxyServer({
  listenHost = "127.0.0.1",
  listenPort = 0,
  upstreamHost = "127.0.0.1",
  upstreamPort,
  allowedOrigins = null,
} = {}) {
  if (!upstreamPort) {
    throw new Error("upstreamPort is required");
  }

  const sockets = new Set();
  let blockWs = false;
  let forceOrigin = null;

  const server = http.createServer((req, res) => {
    if (req.url.startsWith("/api/episodes?")) return void serveEpisodes(req, res);
    const filePath = safePublicPath(req.url || "/");
    if (!filePath) {
      res.writeHead(404);
      res.end("Not found");
      return;
    }
    fs.readFile(filePath, (err, data) => {
      if (err) {
        res.writeHead(404);
        res.end("Not found");
        return;
      }
      const ext = path.extname(filePath);
      res.writeHead(200, {
        "Content-Type": MIME_TYPES[ext] || "application/octet-stream",
        "X-Content-Type-Options": "nosniff",
        "Referrer-Policy": "strict-origin-when-cross-origin",
      });
      res.end(data);
    });
  });

  server.on("upgrade", (req, clientSocket, head) => {
    const pathname = (req.url || "/").split("?")[0];
    if (pathname !== "/ws") {
      clientSocket.write("HTTP/1.1 404 Not Found\r\nConnection: close\r\n\r\n");
      clientSocket.destroy();
      return;
    }
    const addr = server.address();
    const expectedOrigin = forceOrigin || `http://${listenHost}:${addr.port}`;
    const origin = req.headers.origin;
    const originOk = allowedOrigins ? allowedOrigins.includes(origin) : origin === expectedOrigin;
    if (!origin || !originOk) {
      clientSocket.write("HTTP/1.1 403 Forbidden\r\nConnection: close\r\n\r\n");
      clientSocket.destroy();
      return;
    }
    if (blockWs) {
      clientSocket.write("HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\n\r\n");
      clientSocket.destroy();
      return;
    }

    const upstream = net.connect(upstreamPort, upstreamHost, () => {
      const headers = [];
      let hasXff = false;
      for (let i = 0; i < req.rawHeaders.length; i += 2) {
        const key = req.rawHeaders[i];
        const val = req.rawHeaders[i + 1];
        if (key.toLowerCase() === "x-forwarded-for") {
          hasXff = true;
          headers.push(`${key}: ${val}`);
        } else {
          headers.push(`${key}: ${val}`);
        }
      }
      if (!hasXff) {
        const remote = clientSocket.remoteAddress || "127.0.0.1";
        headers.push(`X-Forwarded-For: ${remote}`);
      }
      upstream.write(`${req.method} ${req.url} HTTP/${req.httpVersion}\r\n${headers.join("\r\n")}\r\n\r\n`);
      if (head?.length) {
        upstream.write(head);
      }
      clientSocket.pipe(upstream);
      upstream.pipe(clientSocket);
    });

    const cleanup = () => {
      sockets.delete(clientSocket);
      sockets.delete(upstream);
    };
    sockets.add(clientSocket);
    sockets.add(upstream);
    clientSocket.on("close", () => {
      cleanup();
      upstream.destroy();
    });
    upstream.on("close", () => {
      cleanup();
      clientSocket.destroy();
    });
    clientSocket.on("error", () => upstream.destroy());
    upstream.on("error", () => clientSocket.destroy());
  });

  return new Promise((resolve, reject) => {
    server.on("error", reject);
    server.listen(listenPort, listenHost, () => {
      const addr = server.address();
      resolve({
        port: addr.port,
        origin: `http://${listenHost}:${addr.port}`,
        setBlockWs(value) {
          blockWs = Boolean(value);
        },
        setExpectedOrigin(origin) {
          forceOrigin = origin;
        },
        dropAllWs() {
          for (const s of [...sockets]) {
            s.destroy();
          }
          sockets.clear();
        },
        close() {
          for (const s of [...sockets]) {
            s.destroy();
          }
          return new Promise((r) => server.close(r));
        },
      });
    });
  });
}

if (import.meta.url === `file://${process.argv[1]}`) {
  const port = Number(process.env.PORT || 8080);
  const upstreamPort = Number(process.env.UPSTREAM_PORT || 8787);
  const upstreamHost = process.env.UPSTREAM_HOST || "127.0.0.1";
  const srv = await startProxyServer({ listenPort: port, upstreamHost, upstreamPort });
  console.log(`PshonHub Web dev proxy listening on ${srv.origin} -> ws://${upstreamHost}:${upstreamPort}/ws`);
}
