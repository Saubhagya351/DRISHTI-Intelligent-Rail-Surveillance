// Custom Next.js server with SSE fallback for networks that block WebSocket.
//
// Architecture:
//   server.mjs  ←——WebSocket (localhost)——→  NestJS backend (:3000)
//       ↕
//   Browser (Mac/any device) uses SSE (GET /api/events) + HTTP POST (/api/command)
//
// SSE is plain HTTP, so it works through mobile hotspots & proxies that block WebSocket.

import { createServer } from 'http';
import { parse } from 'url';
import next from 'next';
import { WebSocket } from 'ws';

const dev = process.env.NODE_ENV !== 'production';
const hostname = '0.0.0.0';
const port = parseInt(process.env.PORT || '3001', 10);

const app = next({ dev, hostname, port });
const handle = app.getRequestHandler();

const BACKEND_WS_URL = 'ws://localhost:3000';

// ---------- Shared state ----------
let latestTrainData = {};       // { A: {...}, B: {...} }
let sseClients = new Set();     // Active SSE connections
let backendWs = null;
let backendConnected = false;

// ---------- Backend WebSocket (persistent) ----------
function connectToBackend() {
  if (backendWs && backendWs.readyState === WebSocket.OPEN) return;

  console.log('[SSE Bridge] Connecting to backend...');
  backendWs = new WebSocket(BACKEND_WS_URL);

  backendWs.on('open', () => {
    console.log('[SSE Bridge] Connected to backend!');
    backendConnected = true;
  });

  backendWs.on('message', (raw) => {
    const msg = raw.toString();

    // Store latest train data
    try {
      const data = JSON.parse(msg);
      if (data.trainId && data.state) {
        latestTrainData[data.trainId] = { ...data, localTimestamp: Date.now() };
      }
    } catch (e) { /* ignore parse errors */ }

    // Push to ALL SSE clients instantly
    for (const res of sseClients) {
      try {
        res.write(`data: ${msg}\n\n`);
      } catch (e) {
        sseClients.delete(res);
      }
    }
  });

  backendWs.on('close', () => {
    console.log('[SSE Bridge] Backend disconnected. Retrying in 2s...');
    backendConnected = false;
    setTimeout(connectToBackend, 2000);
  });

  backendWs.on('error', (err) => {
    console.error('[SSE Bridge] Backend error:', err.message);
    backendConnected = false;
  });
}

// ---------- HTTP handlers ----------
function handleApiEvents(req, res) {
  // SSE endpoint — long-lived HTTP connection that pushes data
  res.writeHead(200, {
    'Content-Type': 'text/event-stream',
    'Cache-Control': 'no-cache',
    'Connection': 'keep-alive',
    'Access-Control-Allow-Origin': '*',
  });

  // Send current state immediately so UI doesn't start empty
  const snapshot = JSON.stringify({
    type: 'snapshot',
    trains: latestTrainData,
    connected: backendConnected,
  });
  res.write(`data: ${snapshot}\n\n`);

  sseClients.add(res);
  console.log(`[SSE] Client connected. Total: ${sseClients.size}`);

  req.on('close', () => {
    sseClients.delete(res);
    console.log(`[SSE] Client disconnected. Total: ${sseClients.size}`);
  });
}

function handleApiCommand(req, res) {
  // Receive command from browser via HTTP POST and forward to backend via WebSocket
  let body = '';
  req.on('data', (chunk) => { body += chunk; });
  req.on('end', () => {
    res.setHeader('Access-Control-Allow-Origin', '*');
    res.setHeader('Access-Control-Allow-Methods', 'POST, OPTIONS');
    res.setHeader('Access-Control-Allow-Headers', 'Content-Type');

    if (backendWs && backendWs.readyState === WebSocket.OPEN) {
      backendWs.send(body);
      res.writeHead(200, { 'Content-Type': 'application/json' });
      res.end(JSON.stringify({ ok: true }));
    } else {
      res.writeHead(503, { 'Content-Type': 'application/json' });
      res.end(JSON.stringify({ ok: false, error: 'Backend not connected' }));
    }
  });
}

function handleApiStatus(req, res) {
  res.setHeader('Access-Control-Allow-Origin', '*');
  res.writeHead(200, { 'Content-Type': 'application/json' });
  res.end(JSON.stringify({
    backendConnected,
    sseClients: sseClients.size,
    trains: Object.keys(latestTrainData),
  }));
}

// ---------- Start ----------
app.prepare().then(() => {
  const server = createServer((req, res) => {
    const parsedUrl = parse(req.url, true);
    const { pathname } = parsedUrl;

    // Handle CORS preflight for /api/command
    if (req.method === 'OPTIONS' && pathname === '/api/command') {
      res.setHeader('Access-Control-Allow-Origin', '*');
      res.setHeader('Access-Control-Allow-Methods', 'POST, OPTIONS');
      res.setHeader('Access-Control-Allow-Headers', 'Content-Type');
      res.writeHead(204);
      res.end();
      return;
    }

    if (pathname === '/api/events') {
      return handleApiEvents(req, res);
    }
    if (pathname === '/api/command' && req.method === 'POST') {
      return handleApiCommand(req, res);
    }
    if (pathname === '/api/status') {
      return handleApiStatus(req, res);
    }

    // Everything else → Next.js
    handle(req, res, parsedUrl);
  });

  server.listen(port, hostname, () => {
    console.log(`> Ready on http://${hostname}:${port}`);
    console.log(`> SSE endpoint:  http://${hostname}:${port}/api/events`);
    console.log(`> Command endpoint: POST http://${hostname}:${port}/api/command`);
    connectToBackend();
  });

  // Forward Next.js HMR (Hot Module Replacement) upgrade requests
  // so that the dev server's live-reload works through our custom server
  const upgradeHandler = app.getUpgradeHandler();
  server.on('upgrade', (req, socket, head) => {
    upgradeHandler(req, socket, head);
  });
});
