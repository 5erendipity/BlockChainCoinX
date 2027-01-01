#!/usr/bin/env node
/**
 * PhoeniX Local HTTP Bridge (Node.js built-ins only, zero npm dependencies).
 *
 * Parity implementation of phoenix_bridge.py for systems with Node.js >= 18
 * (including the Portable USB Win64 Node runtime).
 */

import crypto from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { execFile } from 'node:child_process';
import { fileURLToPath } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);

const BASE58_ADDR_RE = /^[1-9A-HJ-NP-Za-km-z]{25,40}$/;

const ALLOWED_RPCS = new Set([
  'help',
  'getinfo',
  'getstakinginfo',
  'getpeerinfo',
  'getconnectioncount',
  'getdifficulty',
  'getcheckpoint',
  'getmininginfo',
  'getnettotals',
  'getblockcount',
  'getblockhash',
  'getbestblockhash',
  'getblock',
  'getblockbynumber',
  'getrawmempool',
  'getrawtransaction',
  'decoderawtransaction',
  'createrawtransaction',
  'signrawtransaction',
  'sendrawtransaction',
  'getbalance',
  'listaccounts',
  'getaddressesbyaccount',
  'listtransactions',
  'gettransaction',
  'listreceivedbyaddress',
  'listaddressgroupings',
  'getnewaddress',
  'validateaddress',
  'sendtoaddress',
  'listunspent',
  'reservebalance',
  'walletpassphrase',
  'walletlock',
  'settxfee',
  'dumpprivkey',
  'importprivkey',
  'dumpwallet',
  'importwallet',
  'backupwallet',
  'checkwallet',
  'repairwallet',
  'addnode',
  'getaddednodeinfo',
  'signmessage',
  'verifymessage',
]);

const CSP_HEADER = [
  "default-src 'self'",
  "script-src 'self'",
  "style-src 'self'",
  "img-src 'self' data: blob:",
  "font-src 'self'",
  "connect-src 'self'",
  "frame-ancestors 'none'",
  "base-uri 'none'",
  "form-action 'self'",
].join('; ');

const STATIC_MIME = {
  '.html': 'text/html; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.js': 'application/javascript; charset=utf-8',
  '.svg': 'image/svg+xml',
  '.png': 'image/png',
  '.ico': 'image/x-icon',
  '.json': 'application/json; charset=utf-8',
};

function parseArgs(argv) {
  const out = { port: 33180, rpcPort: 0, datadir: '', conf: '', lite: false, portable: false, noBrowser: false };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === '--port' && argv[i + 1]) out.port = Number(argv[++i]) || 33180;
    else if (a === '--rpc-port' && argv[i + 1]) out.rpcPort = Number(argv[++i]) || 0;
    else if (a === '--datadir' && argv[i + 1]) out.datadir = argv[++i];
    else if (a === '--conf' && argv[i + 1]) out.conf = argv[++i];
    else if (a === '--lite') out.lite = true;
    else if (a === '--portable') out.portable = true;
    else if (a === '--no-browser') out.noBrowser = true;
  }
  return out;
}

function defaultDatadir(lite) {
  const home = os.homedir();
  if (process.platform === 'win32') {
    const appdata = process.env.APPDATA || path.join(home, 'AppData', 'Roaming');
    return path.join(appdata, lite ? 'blockchaincoinx-qt-lite' : 'blockchaincoinx');
  }
  if (process.platform === 'darwin') {
    return path.join(home, 'Library', 'Application Support', lite ? 'blockchaincoinx-qt-lite' : 'blockchaincoinx');
  }
  return path.join(home, lite ? '.blockchaincoinx-qt-lite' : '.blockchaincoinx');
}

function readConf(confPath) {
  const cfg = {};
  if (!fs.existsSync(confPath)) return cfg;
  try {
    const lines = fs.readFileSync(confPath, 'utf8').split(/\r?\n/);
    for (const raw of lines) {
      const line = raw.trim();
      if (!line || line.startsWith('#')) continue;
      const idx = line.indexOf('=');
      if (idx <= 0) continue;
      cfg[line.slice(0, idx).trim().toLowerCase()] = line.slice(idx + 1).trim();
    }
  } catch {
    // ignore
  }
  return cfg;
}

/**
 * Minimal recursive-descent JSON parser that collects duplicate keys emitted by
 * XCCX json_spirit SMSG RPCs ('message', 'key', 'bucket', 'option') into plural arrays.
 */
function parseJsonPreservingDuplicates(text) {
  let i = 0;
  const len = text.length;
  const skipWs = () => {
    while (i < len && (text[i] === ' ' || text[i] === '\t' || text[i] === '\r' || text[i] === '\n')) i++;
  };
  const parseString = () => {
    const start = i;
    i++; // opening "
    while (i < len) {
      const ch = text[i++];
      if (ch === '\\') i++;
      else if (ch === '"') return JSON.parse(text.slice(start, i));
    }
    throw new SyntaxError('Unterminated JSON string');
  };
  const parseValue = () => {
    skipWs();
    const ch = text[i];
    if (ch === '{') return parseObject();
    if (ch === '[') return parseArray();
    if (ch === '"') return parseString();
    const start = i;
    while (i < len && !',}] \t\r\n'.includes(text[i])) i++;
    return JSON.parse(text.slice(start, i));
  };
  const parseArray = () => {
    const arr = [];
    i++; // [
    skipWs();
    if (text[i] === ']') {
      i++;
      return arr;
    }
    while (i < len) {
      arr.push(parseValue());
      skipWs();
      if (text[i] === ',') {
        i++;
      } else if (text[i] === ']') {
        i++;
        return arr;
      } else {
        throw new SyntaxError('Expected , or ]');
      }
    }
    throw new SyntaxError('Unterminated array');
  };
  const parseObject = () => {
    const obj = {};
    i++; // {
    skipWs();
    if (text[i] === '}') {
      i++;
      return obj;
    }
    while (i < len) {
      skipWs();
      const k = parseString();
      skipWs();
      if (text[i] !== ':') throw new SyntaxError('Expected :');
      i++;
      const v = parseValue();
      if (k === 'message' || k === 'key' || k === 'bucket' || k === 'option') {
        const plural = `${k}s`;
        if (!Array.isArray(obj[plural])) obj[plural] = [];
        obj[plural].push(v);
      } else {
        obj[k] = v;
      }
      skipWs();
      if (text[i] === ',') {
        i++;
      } else if (text[i] === '}') {
        i++;
        return obj;
      } else {
        throw new SyntaxError('Expected , or }');
      }
    }
    throw new SyntaxError('Unterminated object');
  };
  return parseValue();
}

function safeEqual(a, b) {
  const ba = Buffer.from(String(a || ''), 'utf8');
  const bb = Buffer.from(String(b || ''), 'utf8');
  if (ba.length !== bb.length || ba.length === 0) return false;
  return crypto.timingSafeEqual(ba, bb);
}

function rpcCall(rpcPort, authHeader, method, params, preserveDups = false) {
  return new Promise((resolve, reject) => {
    const payload = Buffer.from(JSON.stringify({ jsonrpc: '1.0', id: 'phoenix', method, params }), 'utf8');
    const req = http.request(
      {
        hostname: '127.0.0.1',
        port: rpcPort,
        path: '/',
        method: 'POST',
        timeout: 120_000,
        headers: {
          'Content-Type': 'application/json',
          'Content-Length': String(payload.length),
          Authorization: authHeader,
        },
      },
      (res) => {
        const chunks = [];
        res.on('data', (c) => chunks.push(c));
        res.on('end', () => {
          const raw = Buffer.concat(chunks).toString('utf8');
          if (res.statusCode === 401) {
            reject(new Error('Daemon RPC authentication failed (check rpcuser/rpcpassword in blockchaincoinx.conf).'));
            return;
          }
          try {
            const parsed = preserveDups ? parseJsonPreservingDuplicates(raw) : JSON.parse(raw);
            if (parsed && parsed.error) {
              reject(new Error(parsed.error.message || String(parsed.error)));
              return;
            }
            resolve(parsed ? parsed.result : null);
          } catch {
            reject(new Error(`Daemon RPC HTTP ${res.statusCode}`));
          }
        });
      }
    );
    req.on('timeout', () => {
      req.destroy();
      reject(new Error('Local daemon RPC timed out.'));
    });
    req.on('error', () => {
      reject(new Error('Cannot connect to local blockchaincoinxd RPC on 127.0.0.1.'));
    });
    req.write(payload);
    req.end();
  });
}

function parseLocalKeyLine(line) {
  const parts = String(line || '').split(' - ');
  if (parts.length < 2) return null;
  const address = parts[0].trim();
  const pubkey = parts[1].trim().split(' ')[0].trim();
  const label = parts.length >= 3 ? parts[2].trim() : '';
  return { address, pubkey, label };
}

function parseCookies(header) {
  const out = {};
  for (const part of String(header || '').split(';')) {
    const idx = part.indexOf('=');
    if (idx > 0) out[part.slice(0, idx).trim()] = part.slice(idx + 1).trim();
  }
  return out;
}

function openBrowser(url) {
  if (process.platform === 'win32') {
    execFile('cmd.exe', ['/c', 'start', '', url], () => {});
  } else if (process.platform === 'darwin') {
    execFile('open', [url], () => {});
  } else {
    execFile('xdg-open', [url], () => {});
  }
}

function sanitizeLabel(raw) {
  return String(raw || '')
    .trim()
    .replace(/[\x00-\x1f\x7f]/g, '')
    .slice(0, 64);
}

function loadLabels(labelsPath) {
  if (!fs.existsSync(labelsPath)) return {};
  try {
    const parsed = JSON.parse(fs.readFileSync(labelsPath, 'utf8'));
    if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) return {};
    const out = {};
    for (const [k, v] of Object.entries(parsed)) {
      if (BASE58_ADDR_RE.test(k) && typeof v === 'string') {
        const clean = sanitizeLabel(v);
        if (clean) out[k] = clean;
      }
    }
    return out;
  } catch {
    return {};
  }
}

function saveLabels(labelsPath, labels) {
  fs.mkdirSync(path.dirname(labelsPath), { recursive: true });
  const tmpPath = `${labelsPath}.tmp`;
  fs.writeFileSync(tmpPath, JSON.stringify(labels, null, 2) + '\n', 'utf8');
  fs.renameSync(tmpPath, labelsPath);
}

const VALID_BOOTSTRAP_PHASES = new Set([
  'downloading',
  'verifying',
  'extracting',
  'p2p_fallback',
  'ready',
  'error',
]);

function loadBootstrapStatus(statusPath) {
  if (!fs.existsSync(statusPath)) return null;
  try {
    const stat = fs.statSync(statusPath);
    if (!stat.isFile() || stat.size > 8192) return null;
    const raw = JSON.parse(fs.readFileSync(statusPath, 'utf8'));
    if (!raw || typeof raw !== 'object' || Array.isArray(raw)) return null;
    const phase = String(raw.phase || '').trim().toLowerCase();
    if (!VALID_BOOTSTRAP_PHASES.has(phase)) return null;
    const num = (key) => {
      const v = raw[key];
      return typeof v === 'number' && Number.isFinite(v) && v >= 0 ? v : null;
    };
    const pct = num('percent');
    const message = String(raw.message || '')
      .trim()
      .replace(/[\x00-\x1f\x7f]/g, '')
      .slice(0, 160);
    return {
      phase,
      percent: pct !== null ? Math.max(0, Math.min(100, pct)) : null,
      bytesDone: num('bytesDone'),
      bytesTotal: num('bytesTotal'),
      etaSec: num('etaSec'),
      message,
      updatedAt: num('updatedAt'),
    };
  } catch {
    return null;
  }
}

async function main() {
  const args = parseArgs(process.argv.slice(2));
  let datadir;
  if (args.datadir) {
    datadir = args.datadir;
  } else if (args.portable) {
    datadir = path.resolve(__dirname, '..', '..', 'data');
    fs.mkdirSync(datadir, { recursive: true });
  } else {
    datadir = defaultDatadir(args.lite);
  }
  const confPath = args.conf || path.join(datadir, 'blockchaincoinx.conf');
  const cfg = readConf(confPath);
  const labelsPath = path.join(datadir, 'phoenix-labels.json');
  const bootstrapStatusPath = path.join(datadir, 'phoenix-bootstrap-status.json');
  const labelsCache = loadLabels(labelsPath);

  const rpcUser = process.env.XCCX_RPC_USER || cfg.rpcuser || '';
  const rpcPass = process.env.XCCX_RPC_PASSWORD || cfg.rpcpassword || '';
  const rpcPort = args.rpcPort || Number(cfg.rpcport) || 33100;
  const authHeader = `Basic ${Buffer.from(`${rpcUser}:${rpcPass}`, 'utf8').toString('base64')}`;

  if (!rpcUser || !rpcPass) {
    console.error(`[PhoeniX] Warning: rpcuser/rpcpassword not found in ${confPath} or XCCX_RPC_USER/XCCX_RPC_PASSWORD.`);
  }

  const webUiDir = fs.realpathSync(path.resolve(__dirname, '..', 'web-ui'));
  const bootToken = crypto.randomBytes(32).toString('base64url');
  const sessionToken = crypto.randomBytes(32).toString('base64url');
  let bootConsumed = false;
  let listenPort = args.port;

  const sendJson = (res, status, data, extra = {}) => {
    const body = Buffer.from(JSON.stringify(data), 'utf8');
    res.writeHead(status, {
      'Content-Type': 'application/json; charset=utf-8',
      'Content-Length': String(body.length),
      'Cache-Control': 'no-store',
      'X-Content-Type-Options': 'nosniff',
      'Referrer-Policy': 'no-referrer',
      'Content-Security-Policy': CSP_HEADER,
      ...extra,
    });
    res.end(body);
  };

  const readJsonBody = (req) =>
    new Promise((resolve, reject) => {
      const chunks = [];
      let total = 0;
      req.on('data', (chunk) => {
        total += chunk.length;
        if (total > 256 * 1024) {
          reject(Object.assign(new Error('Request body too large.'), { status: 413 }));
          req.destroy();
          return;
        }
        chunks.push(chunk);
      });
      req.on('end', () => {
        try {
          const raw = Buffer.concat(chunks).toString('utf8') || '{}';
          const parsed = JSON.parse(raw);
          if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) {
            reject(Object.assign(new Error('Expected JSON object.'), { status: 400 }));
            return;
          }
          resolve(parsed);
        } catch {
          reject(Object.assign(new Error('Malformed JSON body.'), { status: 400 }));
        }
      });
    });

  const server = http.createServer(async (req, res) => {
    const allowedHosts = new Set([`127.0.0.1:${listenPort}`, `localhost:${listenPort}`]);
    const allowedOrigins = new Set([`http://127.0.0.1:${listenPort}`, `http://localhost:${listenPort}`]);

    const host = String(req.headers.host || '').trim().toLowerCase();
    if (!allowedHosts.has(host)) {
      sendJson(res, 403, { error: 'Forbidden Host header.' });
      return;
    }

    const urlPath = (req.url || '/').split('?')[0];

    if (req.method === 'GET') {
      const rel = urlPath === '/' || urlPath === '' ? 'index.html' : urlPath.replace(/^\/+/, '');
      if (rel.includes('\0') || rel.split('/').includes('..')) {
        sendJson(res, 404, { error: 'Not found.' });
        return;
      }
      const rawCandidate = path.resolve(webUiDir, rel);
      let resolved;
      try {
        resolved = fs.realpathSync(rawCandidate);
      } catch {
        sendJson(res, 404, { error: 'Not found.' });
        return;
      }
      if (!resolved.startsWith(webUiDir + path.sep) || !fs.statSync(resolved).isFile()) {
        sendJson(res, 404, { error: 'Not found.' });
        return;
      }
      const ext = path.extname(resolved).toLowerCase();
      const body = fs.readFileSync(resolved);
      res.writeHead(200, {
        'Content-Type': STATIC_MIME[ext] || 'application/octet-stream',
        'Content-Length': String(body.length),
        'Cache-Control': 'no-store',
        'X-Content-Type-Options': 'nosniff',
        'Referrer-Policy': 'no-referrer',
        'Content-Security-Policy': CSP_HEADER,
      });
      res.end(body);
      return;
    }

    if (req.method !== 'POST') {
      sendJson(res, 405, { error: 'Method not allowed.' });
      return;
    }

    const origin = String(req.headers.origin || '').trim().toLowerCase();
    const sfs = String(req.headers['sec-fetch-site'] || '').trim().toLowerCase();
    if (!allowedOrigins.has(origin) || (sfs && sfs !== 'same-origin' && sfs !== 'none') || req.headers['x-requested-with'] !== 'PhoeniX') {
      sendJson(res, 403, { error: 'Cross-site request blocked.' });
      return;
    }

    let body;
    try {
      body = await readJsonBody(req);
    } catch (err) {
      sendJson(res, err.status || 400, { error: err.message });
      return;
    }

    if (urlPath === '/api/auth/exchange') {
      if (bootConsumed || !safeEqual(body.token, bootToken)) {
        sendJson(res, 401, { error: 'Invalid or expired launch token.' });
        return;
      }
      bootConsumed = true;
      sendJson(
        res,
        200,
        { ok: true, sessionToken },
        { 'Set-Cookie': `phoenix_session=${sessionToken}; HttpOnly; SameSite=Strict; Path=/` }
      );
      return;
    }

    const cookies = parseCookies(req.headers.cookie);
    const authed =
      safeEqual(req.headers['x-phoenix-session'], sessionToken) ||
      safeEqual(cookies.phoenix_session, sessionToken);
    if (!authed) {
      sendJson(res, 401, { error: 'Session not authenticated. Open PhoeniX via the local launcher.' });
      return;
    }

    if (urlPath === '/api/rpc') {
      const method = String(body.method || '').trim();
      const params = body.params;
      if (!ALLOWED_RPCS.has(method)) {
        sendJson(res, 403, { error: `RPC method '${method}' is not permitted by PhoeniX bridge.` });
        return;
      }
      if (!Array.isArray(params)) {
        sendJson(res, 400, { error: 'RPC params must be a JSON array.' });
        return;
      }
      try {
        const result = await rpcCall(rpcPort, authHeader, method, params, false);
        sendJson(res, 200, { result });
      } catch (err) {
        sendJson(res, 502, { error: err.message });
      }
      return;
    }

    if (urlPath === '/api/smsg/state') {
      const keys = [];
      let inbox = [];
      let outbox = [];
      let buckets = null;
      let enabled = true;
      let locked = false;

      try {
        const rawKeys = await rpcCall(rpcPort, authHeader, 'smsglocalkeys', ['all'], true);
        for (const line of (rawKeys && rawKeys.keys) || []) {
          const parsed = parseLocalKeyLine(line);
          if (parsed) keys.push(parsed);
        }
      } catch (err) {
        if (String(err.message).toLowerCase().includes('disabled')) {
          enabled = false;
        } else {
          sendJson(res, 502, { error: err.message });
          return;
        }
      }

      if (enabled) {
        try {
          buckets = await rpcCall(rpcPort, authHeader, 'smsgbuckets', ['stats'], true);
        } catch {
          buckets = null;
        }
        try {
          const rawIn = await rpcCall(rpcPort, authHeader, 'smsginbox', ['all'], true);
          inbox = ((rawIn && rawIn.messages) || []).filter((m) => m && typeof m === 'object');
        } catch (err) {
          if (String(err.message).toLowerCase().includes('locked')) locked = true;
        }
        if (!locked) {
          try {
            const rawOut = await rpcCall(rpcPort, authHeader, 'smsgoutbox', ['all'], true);
            outbox = ((rawOut && rawOut.messages) || []).filter((m) => m && typeof m === 'object');
          } catch (err) {
            if (String(err.message).toLowerCase().includes('locked')) locked = true;
          }
        }
      }
      sendJson(res, 200, { enabled, locked, keys, inbox, outbox, buckets });
      return;
    }

    if (urlPath === '/api/smsg/send') {
      const to = String(body.to || '').trim();
      const from = String(body.from || '').trim();
      const message = String(body.message || '');
      const anon = Boolean(body.anon);
      if (!to || !message || Buffer.byteLength(message, 'utf8') > 3950) {
        sendJson(res, 400, { error: 'Invalid recipient or message length.' });
        return;
      }
      try {
        const resRpc = anon
          ? await rpcCall(rpcPort, authHeader, 'smsgsendanon', [to, message])
          : await rpcCall(rpcPort, authHeader, 'smsgsend', [from, to, message]);
        if (resRpc && resRpc.error) {
          sendJson(res, 400, { error: String(resRpc.error) });
          return;
        }
        sendJson(res, 200, { ok: true, result: resRpc });
      } catch (err) {
        sendJson(res, 502, { error: err.message });
      }
      return;
    }

    if (urlPath === '/api/smsg/pubkey') {
      const address = String(body.address || '').trim();
      if (!address) {
        sendJson(res, 400, { error: 'Address required.' });
        return;
      }
      try {
        const resRpc = await rpcCall(rpcPort, authHeader, 'smsggetpubkey', [address]);
        sendJson(res, 200, {
          pubkey: resRpc ? resRpc['compressed public key'] || null : null,
          message: resRpc ? resRpc.message || null : null,
        });
      } catch (err) {
        sendJson(res, 502, { error: err.message });
      }
      return;
    }

    if (urlPath === '/api/smsg/addkey') {
      const address = String(body.address || '').trim();
      const pubkey = String(body.pubkey || '').trim();
      if (!address || !pubkey) {
        sendJson(res, 400, { error: 'Address and compressed public key required.' });
        return;
      }
      try {
        const resRpc = await rpcCall(rpcPort, authHeader, 'smsgaddkey', [address, pubkey]);
        sendJson(res, 200, { result: (resRpc && (resRpc.reason || resRpc.result)) || 'Done.' });
      } catch (err) {
        sendJson(res, 502, { error: err.message });
      }
      return;
    }

    if (urlPath === '/api/meta') {
      sendJson(res, 200, {
        datadir,
        portable: args.portable,
        embedded: false,
        requiresEncryption: true,
        bootstrapStatus: loadBootstrapStatus(bootstrapStatusPath),
        labels: { ...labelsCache },
      });
      return;
    }

    if (urlPath === '/api/wallet/encrypt') {
      if (body.confirm !== true) {
        sendJson(res, 400, { error: 'Explicit confirmation is required to encrypt wallet.dat.' });
        return;
      }
      const passphrase = body.passphrase;
      if (typeof passphrase !== 'string') {
        sendJson(res, 400, { error: 'Passphrase must be a string.' });
        return;
      }
      if (passphrase.length < 8 || passphrase.length > 256) {
        sendJson(res, 400, { error: 'Passphrase must be between 8 and 256 characters.' });
        return;
      }
      if (/[\x00-\x1f\x7f]/.test(passphrase)) {
        sendJson(res, 400, { error: 'Passphrase contains unsupported control characters.' });
        return;
      }
      try {
        const resRpc = await rpcCall(rpcPort, authHeader, 'encryptwallet', [passphrase]);
        const message =
          typeof resRpc === 'string' && resRpc.trim()
            ? resRpc
            : 'Wallet encrypted. Daemon is flushing and stopping safely — reopen PhoeniX to unlock.';
        sendJson(res, 200, { ok: true, restarting: true, message });
      } catch (err) {
        sendJson(res, 502, { error: err.message });
      }
      return;
    }

    if (urlPath === '/api/labels') {
      const addr = String(body.address || '').trim();
      const cleanLabel = sanitizeLabel(body.label);
      if (!BASE58_ADDR_RE.test(addr)) {
        sendJson(res, 400, { error: 'Invalid XCCX address format.' });
        return;
      }
      if (cleanLabel) {
        labelsCache[addr] = cleanLabel;
      } else {
        delete labelsCache[addr];
      }
      try {
        saveLabels(labelsPath, labelsCache);
      } catch (err) {
        sendJson(res, 500, { error: `Failed to persist labels: ${err.message}` });
        return;
      }
      sendJson(res, 200, { ok: true, labels: { ...labelsCache } });
      return;
    }

    if (urlPath === '/api/config/read') {
      try {
        if (!fs.existsSync(confPath)) {
          sendJson(res, 200, {
            ok: true,
            path: confPath,
            exists: false,
            content: '',
            canAutoRestart: false,
          });
          return;
        }
        const stat = fs.statSync(confPath);
        if (stat.size > 64 * 1024) {
          sendJson(res, 500, { error: 'blockchaincoinx.conf exceeds the 64 KB editor limit.' });
          return;
        }
        let rawText = fs.readFileSync(confPath, 'utf8');
        if (rawText.charCodeAt(0) === 0xfeff) rawText = rawText.slice(1);
        rawText = rawText.replace(/\r\n/g, '\n').replace(/\r/g, '\n');
        sendJson(res, 200, {
          ok: true,
          path: confPath,
          exists: true,
          content: rawText,
          canAutoRestart: false,
        });
      } catch (err) {
        sendJson(res, 500, { error: `Unable to read blockchaincoinx.conf: ${err.message}` });
      }
      return;
    }

    if (urlPath === '/api/config/write') {
      const content = body.content;
      if (typeof content !== 'string') {
        sendJson(res, 400, { error: 'Config content must be a string.' });
        return;
      }
      let normalized = content.replace(/\r\n/g, '\n').replace(/\r/g, '\n');
      if (/[\x00-\x08\x0b\x0c\x0e-\x1f\x7f]/.test(normalized)) {
        sendJson(res, 400, { error: 'Config contains invalid control characters.' });
        return;
      }
      if (normalized && !normalized.endsWith('\n')) normalized += '\n';
      const rawBuf = Buffer.from(normalized, 'utf8');
      if (rawBuf.length > 64 * 1024) {
        sendJson(res, 400, { error: 'Config file content exceeds 64 KB limit.' });
        return;
      }
      try {
        fs.mkdirSync(path.dirname(confPath), { recursive: true });
        if (fs.existsSync(confPath)) {
          const bakPath = `${confPath}.bak`;
          fs.copyFileSync(confPath, bakPath);
          if (process.platform !== 'win32') fs.chmodSync(bakPath, 0o600);
        }
        const tmpPath = `${confPath}.tmp`;
        fs.writeFileSync(tmpPath, rawBuf);
        if (process.platform !== 'win32') fs.chmodSync(tmpPath, 0o600);
        fs.renameSync(tmpPath, confPath);
        if (process.platform !== 'win32') fs.chmodSync(confPath, 0o600);
        sendJson(res, 200, {
          ok: true,
          path: confPath,
          bytesWritten: rawBuf.length,
          message: 'Saved blockchaincoinx.conf cleanly (previous copy backed up to .bak).',
        });
      } catch (err) {
        sendJson(res, 500, { error: `Failed to save blockchaincoinx.conf: ${err.message}` });
      }
      return;
    }

    if (urlPath === '/api/restart') {
      if (body.confirm !== true) {
        sendJson(res, 400, { error: 'Explicit confirm: true required for safe restart.' });
        return;
      }
      try {
        await rpcCall(rpcPort, authHeader, 'stop', []);
      } catch (err) {
        sendJson(res, 502, { error: err.message });
        return;
      }
      sendJson(res, 200, {
        ok: true,
        restarting: false,
        manualRelaunch: true,
        message: 'Daemon stopped cleanly after flushing wallet.dat & LevelDB. Reopen PhoeniX via launch-phoenix.bat to start with the updated blockchaincoinx.conf.',
      });
      setTimeout(() => {
        server.close(() => process.exit(0));
      }, 600);
      return;
    }

    if (urlPath === '/api/shutdown') {
      if (body.confirm !== true) {
        sendJson(res, 400, { error: 'Explicit confirm: true required for safe shutdown.' });
        return;
      }
      try {
        await rpcCall(rpcPort, authHeader, 'stop', []);
      } catch (err) {
        sendJson(res, 502, { error: err.message });
        return;
      }
      sendJson(res, 200, { ok: true, message: 'Daemon stopping gracefully.' });
      setTimeout(() => {
        server.close(() => process.exit(0));
      }, 600);
      return;
    }

    sendJson(res, 404, { error: 'Unknown API endpoint.' });
  });

  const tryListen = (port) => {
    listenPort = port;
    server.listen(port, '127.0.0.1', () => {
      const launchUrl = `http://127.0.0.1:${port}/#token=${bootToken}`;
      console.log(`[PhoeniX] Loopback UI bridge active on http://127.0.0.1:${port}/ (RPC 127.0.0.1:${rpcPort})`);
      console.log(`[PhoeniX] Open URL (one-time launch token): ${launchUrl}`);
      if (!args.noBrowser) openBrowser(launchUrl);
    });
  };

  server.on('error', (err) => {
    if (err.code === 'EADDRINUSE' && listenPort < args.port + 20) {
      tryListen(listenPort + 1);
    } else {
      console.error('[PhoeniX] Bridge failed:', err.message);
      process.exit(1);
    }
  });

  tryListen(args.port);
}

main();
