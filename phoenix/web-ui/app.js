/*
 * PhoeniX Local Wallet UI — Zero-dependency static browser client.
 * Security contract:
 *  - Never uses innerHTML, outerHTML, or document.write (strict DOM + textContent).
 *  - Exchanges ephemeral #token= fragment into an in-memory session token + HttpOnly cookie,
 *    immediately scrubbing the URL fragment via history.replaceState.
 *  - Never stores auth tokens or passphrases in localStorage or sessionStorage.
 */
(function () {
  'use strict';

  const VIEW_TITLES = {
    overview: 'Overview',
    send: 'Send',
    receive: 'Receive',
    transactions: 'Transactions',
    staking: 'Staking & UTXOs',
    shadowsend: 'ShadowSend',
    node: 'Node',
  };

  const state = {
    view: 'overview',
    previewMode: new URLSearchParams(window.location.search).get('preview') === '1',
    sessionToken: null,
    connected: false,
    info: null,
    staking: null,
    transactions: [],
    receivedAddresses: [],
    utxos: [],
    peers: [],
    smsg: {
      enabled: false,
      locked: false,
      keys: [],
      inbox: [],
      outbox: [],
      buckets: null,
    },
    txFilter: 'all',
    txSearch: '',
    utxoSearch: '',
    selectedQrAddress: null,
    selectedSmsgPeer: null,
    pendingSend: null,
    pollTimer: null,
  };

  const $ = (id) => document.getElementById(id);

  function clearNode(el) {
    while (el && el.firstChild) el.removeChild(el.firstChild);
  }

  function el(tag, className, text) {
    const node = document.createElement(tag);
    if (className) node.className = className;
    if (text !== undefined && text !== null) node.textContent = String(text);
    return node;
  }

  function fmtAmount(val, decimals = 4) {
    if (typeof val !== 'number' || !Number.isFinite(val)) return '—';
    return val.toLocaleString(undefined, {
      minimumFractionDigits: decimals,
      maximumFractionDigits: 8,
    });
  }

  function fmtInt(val) {
    if (typeof val !== 'number' || !Number.isFinite(val)) return '—';
    return Math.round(val).toLocaleString();
  }

  function fmtDuration(sec) {
    if (typeof sec !== 'number' || !Number.isFinite(sec) || sec < 0) return '—';
    if (sec < 60) return `${Math.round(sec)}s`;
    if (sec < 3600) return `${Math.round(sec / 60)}m`;
    if (sec < 86400) return `${(sec / 3600).toFixed(1)}h`;
    return `${(sec / 86400).toFixed(1)}d`;
  }

  function fmtTimestamp(unixSec) {
    if (!unixSec) return '—';
    const d = new Date(unixSec * 1000);
    if (Number.isNaN(d.getTime())) return '—';
    return d.toLocaleString(undefined, {
      month: 'short',
      day: 'numeric',
      hour: '2-digit',
      minute: '2-digit',
    });
  }

  function shortHash(str, head = 10, tail = 8) {
    if (!str || str.length <= head + tail + 3) return str || '—';
    return `${str.slice(0, head)}…${str.slice(-tail)}`;
  }

  function showToast(message, kind) {
    const region = $('toast-region');
    if (!region) return;
    const item = el('div', `toast ${kind === 'ok' ? 'is-ok' : kind === 'err' ? 'is-err' : ''}`);
    item.appendChild(el('span', '', message));
    const close = el('button', 'icon-btn', '×');
    close.type = 'button';
    close.setAttribute('aria-label', 'Dismiss');
    close.addEventListener('click', () => item.remove());
    item.appendChild(close);
    region.appendChild(item);
    window.setTimeout(() => {
      if (item.parentNode) item.remove();
    }, 5500);
  }

  function copyText(text, label) {
    if (!text) return;
    if (navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(text).then(
        () => showToast(`Copied ${label || 'text'} to clipboard.`, 'ok'),
        () => showToast('Clipboard copy blocked by browser.', 'err')
      );
    }
  }

  /* ---- Bridge HTTP Client ---- */
  async function bootstrapAuth() {
    if (state.previewMode) return;
    const hash = window.location.hash || '';
    const match = hash.match(/token=([A-Za-z0-9_-]{24,128})/);
    if (match) {
      const bootToken = match[1];
      // Immediately strip bootstrap token from URL bar & history
      window.history.replaceState(null, '', window.location.pathname + window.location.search);
      try {
        const res = await fetch('/api/auth/exchange', {
          method: 'POST',
          credentials: 'same-origin',
          headers: {
            'Content-Type': 'application/json',
            'X-Requested-With': 'PhoeniX',
          },
          body: JSON.stringify({ token: bootToken }),
        });
        if (res.ok) {
          const data = await res.json();
          if (data && typeof data.sessionToken === 'string') {
            state.sessionToken = data.sessionToken;
          }
        }
      } catch {
        // Handled by connection banner on initial refresh
      }
    }
  }

  async function apiPost(path, payload) {
    const headers = {
      'Content-Type': 'application/json',
      'X-Requested-With': 'PhoeniX',
    };
    if (state.sessionToken) {
      headers['X-Phoenix-Session'] = state.sessionToken;
    }
    const res = await fetch(path, {
      method: 'POST',
      credentials: 'same-origin',
      headers,
      body: JSON.stringify(payload || {}),
    });
    let data = null;
    try {
      data = await res.json();
    } catch {
      data = null;
    }
    if (!res.ok) {
      const msg = (data && (data.error || data.message)) || `Request failed (${res.status})`;
      throw new Error(msg);
    }
    return data;
  }

  async function rpc(method, params) {
    const data = await apiPost('/api/rpc', { method, params: params || [] });
    return data.result;
  }

  /* ---- Navigation ---- */
  function setView(viewName) {
    if (!VIEW_TITLES[viewName]) return;
    state.view = viewName;
    $('topbar-title').textContent = VIEW_TITLES[viewName];

    document.querySelectorAll('#nav-list .nav-item').forEach((btn) => {
      btn.classList.toggle('is-active', btn.dataset.view === viewName);
    });
    Object.keys(VIEW_TITLES).forEach((name) => {
      const sec = $(`view-${name}`);
      if (sec) sec.hidden = name !== viewName;
    });

    const sidebar = document.querySelector('.sidebar');
    if (sidebar) sidebar.classList.remove('is-open');

    if (viewName === 'shadowsend' && state.connected) {
      refreshSmsg();
    }
  }

  function openModal(id) {
    const m = $(id);
    if (m) m.hidden = false;
  }

  function closeModal(id) {
    const m = $(id);
    if (m) m.hidden = true;
  }

  /* ---- Data Refresh ---- */
  async function refreshPreviewMainnet() {
    $('connection-banner').hidden = false;
    $('connection-banner-title').textContent = 'Static UI Preview (No Local Daemon Attached)';
    $('connection-banner-text').textContent =
      'Showing live public mainnet telemetry from the workspace monitor. Run phoenix_bridge.py or phoenix-bridge.mjs alongside local blockchaincoinxd on 127.0.0.1 for live wallet balances, sending, staking, and ShadowSend.';
    $('sidebar-conn-state').textContent = 'Preview';
    $('nd-origin').textContent = window.location.origin;
    $('nd-session-mode').textContent = 'Workspace Static Preview (Read-Only)';

    try {
      const res = await fetch('/api/monitor/snapshot');
      if (!res.ok) return;
      const snap = await res.json();
      const webwal = snap && snap.servers ? snap.servers.webwal : null;
      const height = webwal && webwal.p2p ? webwal.p2p.height : snap?.network?.cryptoidHeight;
      if (typeof height === 'number') {
        $('sidebar-height').textContent = fmtInt(height);
        $('ov-blocks').textContent = fmtInt(height);
        $('ov-version').textContent = (webwal && webwal.p2p && webwal.p2p.subver) || 'Live Mainnet';
        $('nd-version').textContent = (webwal && webwal.p2p && webwal.p2p.subver) || '—';
      }
      if (snap?.network?.cryptoidDifficulty) {
        $('ov-pos-diff').textContent = Number(snap.network.cryptoidDifficulty).toFixed(6);
      }
    } catch {
      // ignore if preview endpoint unavailable
    }
  }

  async function refreshAll() {
    if (state.previewMode) {
      await refreshPreviewMainnet();
      return;
    }

    try {
      const [info, staking, txs, recvs, utxos, peers] = await Promise.all([
        rpc('getinfo'),
        rpc('getstakinginfo').catch(() => null),
        rpc('listtransactions', ['', 200]).catch(() => []),
        rpc('listreceivedbyaddress', [0, true]).catch(() => []),
        rpc('listunspent', [0, 9999999]).catch(() => []),
        rpc('getpeerinfo').catch(() => []),
      ]);

      state.connected = true;
      state.info = info || {};
      state.staking = staking || null;
      state.transactions = Array.isArray(txs) ? txs.slice().reverse() : [];
      state.receivedAddresses = Array.isArray(recvs) ? recvs : [];
      state.utxos = Array.isArray(utxos) ? utxos : [];
      state.peers = Array.isArray(peers) ? peers : [];

      $('connection-banner').hidden = true;
      renderAll();

      if (state.view === 'shadowsend') {
        refreshSmsg();
      }
    } catch (err) {
      state.connected = false;
      $('sidebar-conn-state').textContent = 'Offline';
      $('connection-banner').hidden = false;
      $('connection-banner-title').textContent = 'Unable to reach local PhoeniX bridge';
      $('connection-banner-text').textContent =
        err instanceof Error
          ? err.message
          : 'Confirm blockchaincoinxd is running and reopen the wallet via the PhoeniX launcher.';
    }
  }

  async function refreshSmsg() {
    if (!state.connected) return;
    try {
      const data = await apiPost('/api/smsg/state', {});
      state.smsg = {
        enabled: Boolean(data.enabled),
        locked: Boolean(data.locked),
        keys: Array.isArray(data.keys) ? data.keys : [],
        inbox: Array.isArray(data.inbox) ? data.inbox : [],
        outbox: Array.isArray(data.outbox) ? data.outbox : [],
        buckets: data.buckets || null,
      };
      renderShadowSend();
    } catch (err) {
      showToast(err instanceof Error ? err.message : 'Failed to sync ShadowSend.', 'err');
    }
  }

  /* ---- Renderers ---- */
  function renderAll() {
    const info = state.info || {};
    const stk = state.staking || {};

    const avail = Number(info.balance || 0);
    const stakingAmt = Number(info.stake || 0);
    const immature = Number(info.newmint || 0);
    const total = avail + stakingAmt + immature;

    $('sidebar-conn-state').textContent = 'Connected';
    $('sidebar-height').textContent = fmtInt(info.blocks);
    $('sidebar-peers').textContent = fmtInt(info.connections);

    $('ov-total-balance').textContent = `${fmtAmount(total, 4)} XCCX`;
    const meta = $('ov-balance-meta');
    clearNode(meta);
    meta.appendChild(el('span', 'mono tabular', `Available ${fmtAmount(avail, 4)}`));
    meta.appendChild(el('span', '', '·'));
    meta.appendChild(el('span', 'mono tabular', `Staking ${fmtAmount(stakingAmt, 4)}`));
    meta.appendChild(el('span', '', '·'));
    meta.appendChild(el('span', 'mono tabular', `Immature ${fmtAmount(immature, 4)}`));

    $('ov-blocks').textContent = fmtInt(info.blocks);
    $('ov-version').textContent = info.version || 'BlockChainCoinX';

    const stakingActive = Boolean(stk && stk.staking);
    const stakingEl = $('ov-staking-state');
    stakingEl.textContent = stk ? (stakingActive ? 'Staking Active' : stk.enabled ? 'Idle / Waiting' : 'Disabled') : 'Unavailable';
    stakingEl.className = `metric-value ${stakingActive ? 'status-ok' : ''}`;
    $('ov-staking-sub').textContent = stk
      ? `Search interval ${stk['search-interval'] ?? '—'}s · Expected ${fmtDuration(stk.expectedtime)}`
      : 'Staking info unavailable';

    const diffObj = info.difficulty && typeof info.difficulty === 'object' ? info.difficulty : {};
    $('ov-pos-diff').textContent =
      typeof diffObj['proof-of-stake'] === 'number' ? diffObj['proof-of-stake'].toFixed(6) : '—';
    $('ov-pow-diff').textContent =
      typeof diffObj['proof-of-work'] === 'number' ? `PoW ${diffObj['proof-of-work'].toFixed(6)}` : 'PoW —';

    $('ov-connections').textContent = fmtInt(info.connections);

    const hasLockField = Object.prototype.hasOwnProperty.call(info, 'unlocked_until');
    const unlockedUntil = Number(info.unlocked_until || 0);
    const isLocked = hasLockField && unlockedUntil === 0;
    const lockBtn = $('btn-wallet-lock');
    if (hasLockField) {
      lockBtn.hidden = false;
      lockBtn.textContent = isLocked ? 'Unlock Wallet' : 'Lock Wallet';
      lockBtn.dataset.mode = isLocked ? 'unlock' : 'lock';
      $('ov-lock-state').textContent = isLocked ? 'Wallet encrypted (locked)' : 'Wallet encrypted (unlocked)';
    } else {
      lockBtn.hidden = true;
      $('ov-lock-state').textContent = 'Unencrypted wallet.dat';
    }

    // Send view hints
    $('send-available-hint').textContent = `Available: ${fmtAmount(avail, 8)} XCCX`;
    $('send-fee-rate').textContent = fmtAmount(Number(info.paytxfee || 0), 6);

    // Overview recent transactions
    renderTxTable($('ov-tx-tbody'), state.transactions.slice(0, 8), false);
    renderTransactionsView();
    renderReceiveView();
    renderStakingView();
    renderNodeView();
  }

  function txCategoryLabel(tx) {
    if (tx.category === 'generate' || tx.category === 'immature' || tx.generated) return 'Staked / Minted';
    if (tx.category === 'receive') return 'Received';
    if (tx.category === 'send') return 'Sent';
    return tx.category || 'Transfer';
  }

  function renderTxTable(tbody, list, includeTxid) {
    clearNode(tbody);
    const colSpan = includeTxid ? 6 : 5;
    if (!list.length) {
      const tr = document.createElement('tr');
      const td = el('td', 'empty-cell', 'No matching transactions found.');
      td.colSpan = colSpan;
      tr.appendChild(td);
      tbody.appendChild(tr);
      return;
    }

    list.forEach((tx) => {
      const tr = document.createElement('tr');
      const cat = txCategoryLabel(tx);
      const amt = Number(tx.amount || 0);
      const amtClass = amt > 0 ? 'status-ok' : amt < 0 ? 'status-warn' : '';

      tr.appendChild(el('td', '', cat));
      tr.appendChild(el('td', 'mono', tx.address ? shortHash(tx.address, 12, 8) : 'Internal'));
      if (includeTxid) {
        const txTd = document.createElement('td');
        const btn = el('button', 'text-btn mono', shortHash(tx.txid || '', 10, 8));
        btn.type = 'button';
        btn.title = tx.txid || '';
        btn.addEventListener('click', () => copyText(tx.txid, 'transaction ID'));
        txTd.appendChild(btn);
        tr.appendChild(txTd);
      }
      tr.appendChild(el('td', 'mono tabular', fmtTimestamp(tx.time || tx.timereceived)));
      tr.appendChild(el('td', 'num mono tabular', fmtInt(tx.confirmations)));
      tr.appendChild(el('td', `num mono tabular ${amtClass}`, `${amt > 0 ? '+' : ''}${fmtAmount(amt, 4)}`));
      tbody.appendChild(tr);
    });
  }

  function renderTransactionsView() {
    const q = state.txSearch.trim().toLowerCase();
    const filtered = state.transactions.filter((tx) => {
      if (state.txFilter === 'receive' && tx.category !== 'receive') return false;
      if (state.txFilter === 'send' && tx.category !== 'send') return false;
      if (
        state.txFilter === 'stake' &&
        !(tx.category === 'generate' || tx.category === 'immature' || tx.generated)
      ) {
        return false;
      }
      if (q) {
        const hay = `${tx.address || ''} ${tx.txid || ''} ${tx.account || ''}`.toLowerCase();
        if (!hay.includes(q)) return false;
      }
      return true;
    });
    renderTxTable($('tx-full-tbody'), filtered, true);
  }

  function selectQrAddress(address) {
    state.selectedQrAddress = address;
    const stage = $('qr-stage');
    clearNode(stage);
    if (!address) {
      stage.appendChild(el('div', 'qr-empty', 'Select an address to display its offline QR code.'));
      $('qr-address-text').textContent = '—';
      $('btn-copy-qr-addr').disabled = true;
      return;
    }
    const svg = window.PhoenixQR && window.PhoenixQR.createQrSvgElement(address, 196);
    if (svg) {
      const frame = el('div', 'qr-frame');
      frame.appendChild(svg);
      stage.appendChild(frame);
    } else {
      stage.appendChild(el('div', 'qr-empty', 'QR encoding unavailable for this address length.'));
    }
    $('qr-address-text').textContent = address;
    $('btn-copy-qr-addr').disabled = false;
  }

  function renderReceiveView() {
    const tbody = $('receive-tbody');
    clearNode(tbody);
    if (!state.receivedAddresses.length) {
      const tr = document.createElement('tr');
      const td = el('td', 'empty-cell', 'No receiving addresses yet. Click New Address to create one.');
      td.colSpan = 4;
      tr.appendChild(td);
      tbody.appendChild(tr);
      return;
    }

    if (!state.selectedQrAddress && state.receivedAddresses[0]?.address) {
      selectQrAddress(state.receivedAddresses[0].address);
    }

    state.receivedAddresses.forEach((item) => {
      const tr = document.createElement('tr');
      tr.appendChild(el('td', '', item.account || '(Default)'));
      tr.appendChild(el('td', 'mono', item.address || '—'));
      tr.appendChild(el('td', 'num mono tabular', fmtAmount(Number(item.amount || 0), 4)));

      const actTd = el('td', 'num');
      const qrBtn = el('button', 'btn btn-secondary btn-sm', 'QR');
      qrBtn.type = 'button';
      qrBtn.addEventListener('click', () => selectQrAddress(item.address));
      const cpBtn = el('button', 'btn btn-secondary btn-sm', 'Copy');
      cpBtn.type = 'button';
      cpBtn.style.marginLeft = '6px';
      cpBtn.addEventListener('click', () => copyText(item.address, 'address'));
      actTd.appendChild(qrBtn);
      actTd.appendChild(cpBtn);
      tr.appendChild(actTd);
      tbody.appendChild(tr);
    });
  }

  function renderStakingView() {
    const stk = state.staking || {};
    $('stk-weight').textContent = fmtInt(stk.weight);
    $('stk-netweight').textContent = `Network ${fmtInt(stk.netstakeweight)}`;
    $('stk-expected').textContent = fmtDuration(stk.expectedtime);
    $('stk-status').textContent = stk.staking ? 'Staking active' : stk.enabled ? 'Waiting for mature UTXOs' : 'Disabled';
    $('stk-interval').textContent = stk['search-interval'] !== undefined ? `${stk['search-interval']}s` : '—';

    const utxoTotal = state.utxos.reduce((acc, u) => acc + Number(u.amount || 0), 0);
    $('stk-utxo-count').textContent = fmtInt(state.utxos.length);
    $('stk-utxo-total').textContent = `Total ${fmtAmount(utxoTotal, 4)} XCCX`;

    const q = state.utxoSearch.trim().toLowerCase();
    const list = state.utxos.filter((u) => {
      if (!q) return true;
      return `${u.address || ''} ${u.txid || ''}`.toLowerCase().includes(q);
    });

    const tbody = $('utxo-tbody');
    clearNode(tbody);
    if (!list.length) {
      const tr = document.createElement('tr');
      const td = el('td', 'empty-cell', 'No matching UTXOs.');
      td.colSpan = 5;
      tr.appendChild(td);
      tbody.appendChild(tr);
      return;
    }

    list.slice(0, 250).forEach((u) => {
      const tr = document.createElement('tr');
      const confs = Number(u.confirmations || 0);
      const mature = confs >= 56; // ~1h min stake age at ~64s blocks
      tr.appendChild(el('td', 'mono', shortHash(u.address || '', 12, 8)));
      tr.appendChild(el('td', 'mono', `${shortHash(u.txid || '', 10, 6)}:${u.vout}`));
      tr.appendChild(el('td', 'num mono tabular', fmtInt(confs)));
      tr.appendChild(el('td', mature ? 'status-ok' : 'status-warn', mature ? 'Stake-ready' : 'Maturing'));
      tr.appendChild(el('td', 'num mono tabular', fmtAmount(Number(u.amount || 0), 4)));
      tbody.appendChild(tr);
    });
  }

  function formatSmsgText(raw) {
    if (typeof raw !== 'string') return '';
    const trimmed = raw.trim();
    if (trimmed.startsWith('{') && trimmed.endsWith('}')) {
      try {
        const parsed = JSON.parse(trimmed);
        if (parsed && parsed.t === 'img_chunk' && typeof parsed.idx === 'number' && typeof parsed.tot === 'number') {
          return `[ShadowSend Image Chunk ${parsed.idx + 1}/${parsed.tot} · id ${String(parsed.id || '').slice(0, 8)} — Stage 3 image renderer]`;
        }
      } catch {
        // Plain text JSON-like string
      }
    }
    return raw;
  }

  function renderShadowSend() {
    const select = $('smsg-from-select');
    const prevVal = select.value;
    clearNode(select);
    if (state.smsg.keys.length === 0) {
      const opt = el('option', '', state.smsg.enabled ? 'No local SMSG keys found' : 'SMSG disabled on daemon');
      opt.value = '';
      select.appendChild(opt);
    } else {
      state.smsg.keys.forEach((k) => {
        const opt = el('option', '', `${shortHash(k.address, 10, 8)}${k.label ? ` (${k.label})` : ''}`);
        opt.value = k.address;
        select.appendChild(opt);
      });
      if (prevVal && state.smsg.keys.some((k) => k.address === prevVal)) {
        select.value = prevVal;
      }
    }

    const totalBuckets = state.smsg.buckets && state.smsg.buckets.total;
    $('smsg-bucket-summary').textContent = totalBuckets
      ? `Buckets: ${totalBuckets.buckets} · Messages: ${totalBuckets.messages} · ${totalBuckets.size}`
      : state.smsg.locked
        ? 'Unlock wallet to decrypt inbox/outbox.'
        : 'Buckets: —';

    // Group inbox + outbox by peer address
    const byPeer = new Map();
    const pushMsg = (peer, item) => {
      const key = peer || 'Anonymous';
      if (!byPeer.has(key)) byPeer.set(key, []);
      byPeer.get(key).push(item);
    };

    state.smsg.inbox.forEach((m) => {
      pushMsg(m.from || 'Anonymous', {
        direction: 'in',
        peer: m.from || 'Anonymous',
        from: m.from || 'Anonymous',
        to: m.to || '',
        time: m.received || m.sent || '',
        text: formatSmsgText(m.text || ''),
      });
    });

    state.smsg.outbox.forEach((m) => {
      pushMsg(m.to || 'Unknown', {
        direction: 'out',
        peer: m.to || 'Unknown',
        from: m.from || '',
        to: m.to || '',
        time: m.sent || '',
        text: formatSmsgText(m.text || ''),
      });
    });

    const threadList = $('smsg-thread-list');
    clearNode(threadList);
    const peers = Array.from(byPeer.keys());
    if (!peers.length) {
      threadList.appendChild(
        el(
          'div',
          'empty-inline',
          state.smsg.locked ? 'Wallet is locked. Unlock to view encrypted messages.' : 'No encrypted messages yet.'
        )
      );
    } else {
      if (!state.selectedSmsgPeer || !byPeer.has(state.selectedSmsgPeer)) {
        state.selectedSmsgPeer = peers[0];
      }
      peers.forEach((peer) => {
        const msgs = byPeer.get(peer) || [];
        const latest = msgs[msgs.length - 1];
        const btn = el('button', `thread-btn ${peer === state.selectedSmsgPeer ? 'is-active' : ''}`);
        btn.type = 'button';
        btn.appendChild(el('div', 'thread-addr', peer));
        btn.appendChild(el('div', 'thread-preview', latest ? latest.text : ''));
        btn.addEventListener('click', () => {
          state.selectedSmsgPeer = peer;
          if (peer !== 'Anonymous' && peer !== 'Unknown') {
            $('smsg-to-addr').value = peer;
          }
          renderShadowSend();
        });
        threadList.appendChild(btn);
      });
    }

    const stream = $('smsg-message-stream');
    clearNode(stream);
    const activeMsgs = state.selectedSmsgPeer ? byPeer.get(state.selectedSmsgPeer) || [] : [];
    $('smsg-active-peer').textContent = state.selectedSmsgPeer
      ? `Conversation · ${shortHash(state.selectedSmsgPeer, 12, 8)}`
      : 'Encrypted Messages';

    if (!activeMsgs.length) {
      stream.appendChild(el('div', 'empty-inline', 'Select a conversation or compose a new encrypted message below.'));
    } else {
      activeMsgs.forEach((m) => {
        const item = el('div', `msg-item ${m.direction === 'out' ? 'is-outgoing' : ''}`);
        const meta = el('div', 'msg-meta');
        meta.appendChild(el('span', '', m.direction === 'out' ? 'Sent' : 'Received'));
        meta.appendChild(el('span', 'mono', m.time));
        item.appendChild(meta);
        item.appendChild(el('div', 'msg-text', m.text));
        stream.appendChild(item);
      });
      stream.scrollTop = stream.scrollHeight;
    }
  }

  function renderNodeView() {
    const info = state.info || {};
    $('nd-version').textContent = info.version || '—';
    $('nd-proto').textContent = info.protocolversion !== undefined ? String(info.protocolversion) : '—';
    $('nd-wallet-ver').textContent = info.walletversion !== undefined ? String(info.walletversion) : '—';
    $('nd-supply').textContent =
      typeof info.moneysupply === 'number' ? `${fmtAmount(info.moneysupply, 2)} XCCX` : '—';
    $('nd-offset').textContent = info.timeoffset !== undefined ? `${info.timeoffset}s` : '—';
    $('nd-origin').textContent = window.location.origin;
    $('nd-session-mode').textContent = state.sessionToken ? 'Authenticated Loopback Session' : 'Cookie Session';

    $('nd-peer-count').textContent = `${state.peers.length} peers`;
    const tbody = $('nd-peers-tbody');
    clearNode(tbody);
    if (!state.peers.length) {
      const tr = document.createElement('tr');
      const td = el('td', 'empty-cell', 'No connected peers reported.');
      td.colSpan = 4;
      tr.appendChild(td);
      tbody.appendChild(tr);
      return;
    }

    state.peers.forEach((p) => {
      const tr = document.createElement('tr');
      tr.appendChild(el('td', 'mono', p.addr || '—'));
      tr.appendChild(el('td', 'mono', p.subver || '—'));
      tr.appendChild(el('td', 'num mono tabular', fmtInt(p.startingheight)));
      tr.appendChild(el('td', '', p.inbound ? 'Inbound' : 'Outbound'));
      tbody.appendChild(tr);
    });
  }

  /* ---- Event Wiring ---- */
  function bindEvents() {
    document.querySelectorAll('#nav-list .nav-item').forEach((btn) => {
      btn.addEventListener('click', () => setView(btn.dataset.view));
    });

    $('btn-mobile-nav').addEventListener('click', () => {
      const sb = document.querySelector('.sidebar');
      if (sb) sb.classList.toggle('is-open');
    });

    $('btn-refresh').addEventListener('click', () => refreshAll());
    $('btn-retry-conn').addEventListener('click', () => refreshAll());
    $('btn-quick-send').addEventListener('click', () => setView('send'));
    $('ov-btn-send').addEventListener('click', () => setView('send'));
    $('ov-btn-receive').addEventListener('click', () => setView('receive'));
    $('ov-view-all-tx').addEventListener('click', () => setView('transactions'));

    // Modal closers
    document.querySelectorAll('[data-close-modal]').forEach((btn) => {
      btn.addEventListener('click', () => closeModal(btn.dataset.closeModal));
    });

    // Lock / Unlock wallet
    $('btn-wallet-lock').addEventListener('click', async () => {
      if ($('btn-wallet-lock').dataset.mode === 'unlock') {
        $('unlock-passphrase').value = '';
        openModal('modal-unlock');
      } else {
        try {
          await rpc('walletlock');
          showToast('Wallet locked.', 'ok');
          refreshAll();
        } catch (err) {
          showToast(err instanceof Error ? err.message : 'Failed to lock wallet.', 'err');
        }
      }
    });

    $('form-unlock').addEventListener('submit', async (e) => {
      e.preventDefault();
      const passphrase = $('unlock-passphrase').value;
      const timeout = Math.max(15, parseInt($('unlock-timeout').value, 10) || 600);
      const stakingOnly = $('unlock-staking-only').checked;
      $('unlock-passphrase').value = '';
      try {
        await rpc('walletpassphrase', [passphrase, timeout, stakingOnly]);
        closeModal('modal-unlock');
        showToast(stakingOnly ? 'Wallet unlocked for staking.' : 'Wallet unlocked.', 'ok');
        refreshAll();
      } catch (err) {
        showToast(err instanceof Error ? err.message : 'Unlock failed.', 'err');
      }
    });

    // Validate address
    $('btn-validate-addr').addEventListener('click', async () => {
      const addr = $('send-address').value.trim();
      if (!addr) return;
      try {
        const res = await rpc('validateaddress', [addr]);
        const hint = $('send-addr-status');
        if (res && res.isvalid) {
          hint.textContent = res.ismine ? 'Valid XCCX address (belongs to this wallet).' : 'Valid XCCX address.';
          hint.className = 'field-hint status-ok';
        } else {
          hint.textContent = 'Invalid XCCX address.';
          hint.className = 'field-hint status-err';
        }
      } catch (err) {
        showToast(err instanceof Error ? err.message : 'Validation failed.', 'err');
      }
    });

    // Send review
    $('form-send').addEventListener('submit', async (e) => {
      e.preventDefault();
      if (!state.connected) {
        showToast('Connect to a local daemon before sending.', 'err');
        return;
      }
      const address = $('send-address').value.trim();
      const amount = Number($('send-amount').value);
      const comment = $('send-comment').value.trim();
      if (!address || !Number.isFinite(amount) || amount <= 0) {
        showToast('Enter a valid recipient address and positive amount.', 'err');
        return;
      }
      try {
        const valid = await rpc('validateaddress', [address]);
        if (!valid || !valid.isvalid) {
          showToast('Daemon rejected recipient address as invalid.', 'err');
          return;
        }
      } catch (err) {
        showToast(err instanceof Error ? err.message : 'Address check failed.', 'err');
        return;
      }
      state.pendingSend = { address, amount, comment };
      $('confirm-send-addr').textContent = address;
      $('confirm-send-amount').textContent = `${fmtAmount(amount, 8)} XCCX`;
      $('confirm-send-comment').textContent = comment || '(None)';
      openModal('modal-confirm-send');
    });

    $('btn-confirm-send-exec').addEventListener('click', async () => {
      if (!state.pendingSend) return;
      const { address, amount, comment } = state.pendingSend;
      const params = comment ? [address, amount, comment] : [address, amount];
      try {
        const txid = await rpc('sendtoaddress', params);
        closeModal('modal-confirm-send');
        state.pendingSend = null;
        $('form-send').reset();
        showToast(`Broadcast succeeded · txid ${shortHash(String(txid || ''), 12, 8)}`, 'ok');
        refreshAll();
      } catch (err) {
        showToast(err instanceof Error ? err.message : 'Send failed.', 'err');
      }
    });

    // New receive address
    $('btn-new-address').addEventListener('click', async () => {
      if (!state.connected) {
        showToast('Connect to a local daemon first.', 'err');
        return;
      }
      const label = $('new-addr-label').value.trim();
      try {
        const addr = await rpc('getnewaddress', label ? [label] : []);
        $('new-addr-label').value = '';
        selectQrAddress(String(addr));
        showToast(`Created receiving address ${shortHash(String(addr), 12, 8)}.`, 'ok');
        refreshAll();
      } catch (err) {
        showToast(err instanceof Error ? err.message : 'Could not create address.', 'err');
      }
    });

    $('btn-copy-qr-addr').addEventListener('click', () => {
      copyText(state.selectedQrAddress, 'receiving address');
    });

    // Transaction filters
    document.querySelectorAll('#tx-filter-group .seg-btn').forEach((btn) => {
      btn.addEventListener('click', () => {
        state.txFilter = btn.dataset.filter || 'all';
        document.querySelectorAll('#tx-filter-group .seg-btn').forEach((b) => {
          b.classList.toggle('is-active', b === btn);
        });
        renderTransactionsView();
      });
    });

    $('tx-search').addEventListener('input', (e) => {
      state.txSearch = e.target.value || '';
      renderTransactionsView();
    });

    // Staking reservebalance
    $('form-reserve').addEventListener('submit', async (e) => {
      e.preventDefault();
      if (!state.connected) {
        showToast('Connect to a local daemon first.', 'err');
        return;
      }
      const enabled = $('reserve-enabled').checked;
      const amt = Number($('reserve-amount').value || 0);
      try {
        const res = await rpc('reservebalance', enabled ? [true, Math.max(0, amt)] : [false]);
        const cur = res && typeof res.reservebalance === 'number' ? fmtAmount(res.reservebalance, 4) : '0';
        $('reserve-current-text').textContent = `Current reserve: ${cur} XCCX`;
        showToast(`Reserve balance updated (${enabled ? `${cur} XCCX` : 'disabled'}).`, 'ok');
        refreshAll();
      } catch (err) {
        showToast(err instanceof Error ? err.message : 'Failed to update reservebalance.', 'err');
      }
    });

    $('utxo-search').addEventListener('input', (e) => {
      state.utxoSearch = e.target.value || '';
      renderStakingView();
    });

    // ShadowSend actions
    $('btn-smsg-refresh').addEventListener('click', () => refreshSmsg());

    $('btn-smsg-lookup').addEventListener('click', async () => {
      const addr = $('smsg-to-addr').value.trim();
      if (!addr) return;
      try {
        const res = await apiPost('/api/smsg/pubkey', { address: addr });
        if (res.pubkey) {
          $('smsg-compose-hint').textContent = `PubKey found: ${shortHash(res.pubkey, 14, 10)}`;
          $('smsg-compose-hint').className = 'field-hint status-ok';
        } else {
          $('smsg-compose-hint').textContent = res.message || 'Public key not found in wallet or SMSG DB.';
          $('smsg-compose-hint').className = 'field-hint status-warn';
        }
      } catch (err) {
        showToast(err instanceof Error ? err.message : 'PubKey lookup failed.', 'err');
      }
    });

    $('form-smsg-addkey').addEventListener('submit', async (e) => {
      e.preventDefault();
      const address = $('smsg-key-addr').value.trim();
      const pubkey = $('smsg-key-pub').value.trim();
      if (!address || !pubkey) return;
      try {
        const res = await apiPost('/api/smsg/addkey', { address, pubkey });
        showToast(res.result || 'Contact key updated.', 'ok');
        $('form-smsg-addkey').reset();
      } catch (err) {
        showToast(err instanceof Error ? err.message : 'Failed to add contact key.', 'err');
      }
    });

    $('form-smsg-send').addEventListener('submit', async (e) => {
      e.preventDefault();
      const from = $('smsg-from-select').value;
      const to = $('smsg-to-addr').value.trim();
      const message = $('smsg-body').value;
      const anon = $('smsg-anon-toggle').checked;
      if (!to || !message.trim()) return;
      if (!anon && !from) {
        showToast('Select a local SMSG sending address or enable Anonymous.', 'err');
        return;
      }
      try {
        await apiPost('/api/smsg/send', { from, to, message, anon });
        $('smsg-body').value = '';
        state.selectedSmsgPeer = to;
        showToast('Encrypted ShadowSend message queued.', 'ok');
        refreshSmsg();
      } catch (err) {
        showToast(err instanceof Error ? err.message : 'ShadowSend failed.', 'err');
      }
    });
  }

  async function init() {
    bindEvents();
    await bootstrapAuth();
    await refreshAll();
    if (!state.previewMode) {
      state.pollTimer = window.setInterval(refreshAll, 15000);
    }
  }

  init();
})();
