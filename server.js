"use strict";

const crypto = require("crypto");
const fs = require("fs");
const http = require("http");
const path = require("path");

const HOST = process.env.HEARX_BIND || process.env.NOISEX_BIND || "0.0.0.0";
const PORT = Number(process.env.HEARX_PORT || process.env.NOISEX_PORT || 8080);
const MAX_BODY_BYTES = 8192;
const TOKEN_FILE = path.join(__dirname, ".noisex-device-token");
const INDEX_FILE = path.join(__dirname, "index.html");
const ALLOWED_CLIENTS = new Set(
  (process.env.HEARX_ALLOWED_CLIENTS || process.env.NOISEX_ALLOWED_CLIENTS || "")
    .split(",")
    .map(address => address.trim())
    .filter(Boolean)
);

if (!Number.isInteger(PORT) || PORT < 1 || PORT > 65535) {
  throw new Error("HEARX_PORT / NOISEX_PORT must be a valid TCP port.");
}

function loadDeviceToken() {
  const configured = process.env.HEARX_DEVICE_TOKEN || process.env.NOISEX_DEVICE_TOKEN;
  if (configured) {
    if (configured.trim().length < 32) {
      throw new Error("HEARX_DEVICE_TOKEN / NOISEX_DEVICE_TOKEN must be at least 32 characters.");
    }
    return configured.trim();
  }

  try {
    const saved = fs.readFileSync(TOKEN_FILE, "utf8").trim();
    if (saved.length < 32) throw new Error("The saved device token is invalid.");
    return saved;
  } catch (error) {
    if (error.code !== "ENOENT") throw error;
  }

  const generated = crypto.randomBytes(32).toString("hex");
  try {
    fs.writeFileSync(TOKEN_FILE, generated + "\n", { flag: "wx", mode: 0o600 });
    console.log("Generated a device token and saved it in .noisex-device-token.");
    console.log("Copy that token into the ESP32 firmware configuration. Do not share it publicly.");
    return generated;
  } catch (error) {
    if (error.code !== "EEXIST") throw error;
    const saved = fs.readFileSync(TOKEN_FILE, "utf8").trim();
    if (saved.length < 32) throw new Error("The saved device token is invalid.");
    return saved;
  }
}

const DEVICE_TOKEN = loadDeviceToken();
let latestReading = null;

function sendJson(response, status, value) {
  response.writeHead(status, {
    "Content-Type": "application/json; charset=utf-8",
    "Cache-Control": "no-store",
    "X-Content-Type-Options": "nosniff"
  });
  response.end(JSON.stringify(value));
}

function isAllowedClient(request) {
  const remoteAddress = request.socket.remoteAddress || "";
  const normalizedAddress = remoteAddress.startsWith("::ffff:")
    ? remoteAddress.slice(7)
    : remoteAddress;
  return normalizedAddress === "127.0.0.1" ||
    normalizedAddress === "::1" ||
    ALLOWED_CLIENTS.has(normalizedAddress);
}

function authorized(request) {
  const header = request.headers.authorization || "";
  const supplied = header.startsWith("Bearer ") ? header.slice(7).trim() : "";
  const suppliedBytes = Buffer.from(supplied);
  const expectedBytes = Buffer.from(DEVICE_TOKEN);
  return suppliedBytes.length === expectedBytes.length &&
    crypto.timingSafeEqual(suppliedBytes, expectedBytes);
}

function readJsonBody(request) {
  return new Promise((resolve, reject) => {
    const chunks = [];
    let size = 0;
    let settled = false;

    request.on("data", chunk => {
      size += chunk.length;
      if (size > MAX_BODY_BYTES) {
        settled = true;
        reject(Object.assign(new Error("Request body is too large."), { status: 413 }));
        request.resume();
        return;
      }
      chunks.push(chunk);
    });

    request.on("end", () => {
      if (settled) return;
      try {
        const body = Buffer.concat(chunks).toString("utf8");
        resolve(JSON.parse(body));
      } catch (_) {
        reject(Object.assign(new Error("Request body must be valid JSON."), { status: 400 }));
      }
    });

    request.on("error", error => {
      if (!settled) reject(error);
    });
  });
}

function validCoordinatePair(body) {
  const hasLatitude = body.latitude !== undefined;
  const hasLongitude = body.longitude !== undefined;
  if (!hasLatitude && !hasLongitude) return true;
  if (!hasLatitude || !hasLongitude) return false;
  return Number.isFinite(body.latitude) && body.latitude >= -90 && body.latitude <= 90 &&
    Number.isFinite(body.longitude) && body.longitude >= -180 && body.longitude <= 180;
}

async function handleRequest(request, response) {
  const url = new URL(request.url, "http://localhost");

  if (!isAllowedClient(request)) {
    sendJson(response, 403, { error: "Client address is not allowed." });
    return;
  }

  if (request.method === "GET" && (url.pathname === "/" || url.pathname === "/index.html")) {
    response.writeHead(200, {
      "Content-Type": "text/html; charset=utf-8",
      "Cache-Control": "no-store",
      "X-Content-Type-Options": "nosniff"
    });
    fs.createReadStream(INDEX_FILE).pipe(response);
    return;
  }

  if (request.method === "GET" && url.pathname === "/api/status") {
    const deviceGps = latestReading && latestReading.latitude !== undefined
      ? {
          latitude: latestReading.latitude,
          longitude: latestReading.longitude,
          label: latestReading.deviceId + " GPS"
        }
      : null;

    sendJson(response, 200, {
      deviceSignal: latestReading
        ? {
            relativeLevel: latestReading.relativeLevel,
            deviceId: latestReading.deviceId,
            timestamp: latestReading.timestamp
          }
        : null,
      lastDeviceSeenAt: latestReading ? latestReading.timestamp : null,
      deviceGps
    });
    return;
  }

  if (url.pathname === "/api/device/reading" && request.method !== "POST") {
    response.setHeader("Allow", "POST");
    sendJson(response, 405, { error: "Use POST to send device readings. The dashboard reads GET /api/status." });
    return;
  }

  if (request.method === "POST" && url.pathname === "/api/device/reading") {
    if (!authorized(request)) {
      sendJson(response, 401, { error: "Unauthorized device token." });
      return;
    }

    let body;
    try {
      body = await readJsonBody(request);
    } catch (error) {
      sendJson(response, error.status || 400, { error: error.message || "Invalid request." });
      return;
    }

    if (!body || typeof body !== "object" || Array.isArray(body) ||
        typeof body.relativeLevel !== "number" || !Number.isFinite(body.relativeLevel) ||
        body.relativeLevel < 0 || body.relativeLevel > 100) {
      sendJson(response, 400, { error: "relativeLevel must be a number from 0 to 100." });
      return;
    }

    if (!validCoordinatePair(body)) {
      sendJson(response, 400, { error: "Provide both latitude and longitude within valid ranges, or omit both." });
      return;
    }

    const deviceId = typeof body.deviceId === "string" && body.deviceId.trim()
      ? body.deviceId.trim().slice(0, 80)
      : "HearX-ESP32";
    latestReading = {
      deviceId,
      relativeLevel: Math.round(body.relativeLevel * 10) / 10,
      timestamp: new Date().toISOString(),
      ...(body.latitude === undefined ? {} : {
        latitude: body.latitude,
        longitude: body.longitude
      })
    };

    sendJson(response, 201, { ok: true, receivedAt: latestReading.timestamp });
    return;
  }

  if (url.pathname.startsWith("/api/")) {
    sendJson(response, 404, { error: "API route not found." });
    return;
  }

  response.writeHead(404, { "Content-Type": "text/plain; charset=utf-8" });
  response.end("Not found");
}

const server = http.createServer((request, response) => {
  handleRequest(request, response).catch(error => {
    console.error("Request failed:", error.message);
    if (!response.headersSent) sendJson(response, 500, { error: "Internal server error." });
    else response.destroy();
  });
});

server.on("error", error => {
  console.error("Hear X server failed:", error.message);
  process.exitCode = 1;
});

server.listen(PORT, HOST, () => {
  console.log("Hear X server listening at http://" + HOST + ":" + PORT + "/");
  console.log("Device readings require Authorization: Bearer <device token>.");
  if (HOST === "127.0.0.1" || HOST === "localhost") {
    console.log("For Wi-Fi access, set HEARX_BIND to this computer's LAN IPv4 and HEARX_ALLOWED_CLIENTS to trusted client IPv4 addresses.");
  }
  if (HOST !== "127.0.0.1" && HOST !== "localhost") {
    console.log("Allowed network clients: " + (ALLOWED_CLIENTS.size ? [...ALLOWED_CLIENTS].join(", ") : "none"));
  }
});
