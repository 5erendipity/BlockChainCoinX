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
    shuttingDown: false,
    meta: {
      datadir: '',
      portable: false,
      embedded: false,
    },
    labels: {},
    internalAddrs: new Set(),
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
    smsgComposingNew: false,
    editingLabelAddr: null,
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

  /* ---- Address Ownership & Natural Labels ---- */
  function isInternalAddress(address) {
    return Boolean(address && state.internalAddrs.has(address));
  }

  function getAddressLabel(address) {
    if (!address) return '';
    const custom = state.labels && typeof state.labels[address] === 'string' ? state.labels[address].trim() : '';
    if (custom) return custom;
    const recv = state.receivedAddresses.find((r) => r && r.address === address && r.account);
    if (recv && recv.account) return String(recv.account);
    const key = state.smsg.keys.find((k) => k && k.address === address && k.label);
    if (key && key.label) return String(key.label);
    return '';
  }

  function rebuildInternalAddressSet(groupings) {
    const owned = new Set();
    state.receivedAddresses.forEach((r) => {
      if (r && r.address) owned.add(String(r.address));
    });
    state.utxos.forEach((u) => {
      if (u && u.address) owned.add(String(u.address));
    });
    state.smsg.keys.forEach((k) => {
      if (k && k.address) owned.add(String(k.address));
    });
    state.transactions.forEach((tx) => {
      if (
        tx &&
        tx.address &&
        (tx.category === 'receive' || tx.category === 'generate' || tx.category === 'immature' || tx.generated)
      ) {
        owned.add(String(tx.address));
      }
    });
    if (Array.isArray(groupings)) {
      groupings.forEach((group) => {
        if (!Array.isArray(group)) return;
        group.forEach((entry) => {
          if (Array.isArray(entry) && typeof entry[0] === 'string' && entry[0]) {
            owned.add(entry[0]);
          }
        });
      });
    }
    state.internalAddrs = owned;
  }

  function openLabelModal(address) {
    if (!address) return;
    state.editingLabelAddr = address;
    const internal = isInternalAddress(address);
    $('label-modal-addr').textContent = address;
    const kindEl = $('label-modal-kind');
    kindEl.textContent = internal ? 'Internal (Your Wallet)' : 'External Contact / Address';
    kindEl.className = internal ? 'status-ok' : 'meta-text';
    $('label-modal-input').value = getAddressLabel(address);
    openModal('modal-label');
    window.setTimeout(() => {
      const inp = $('label-modal-input');
      if (inp) {
        inp.focus();
        inp.select();
      }
    }, 30);
  }

  function renderAddressButton(address, showFull) {
    if (!address) {
      return el('span', 'meta-text', 'Internal');
    }
    const internal = isInternalAddress(address);
    const label = getAddressLabel(address);
    const btn = el('button', `addr-btn ${internal ? 'is-internal' : 'is-external'}`);
    btn.type = 'button';
    btn.title = `${address} (${internal ? 'Internal wallet address' : 'External address'}) — Click to edit label`;

    if (label) {
      btn.appendChild(el('span', 'addr-label', label));
      btn.appendChild(el('span', 'addr-hash-sub mono', showFull ? address : shortHash(address, 10, 8)));
    } else {
      btn.appendChild(el('span', 'mono', showFull ? address : shortHash(address, 12, 8)));
    }

    btn.addEventListener('click', () => openLabelModal(address));
    return btn;
  }

  /* ---- Bridge HTTP Client ---- */
  async function bootstrapAuth() {
    if (state.previewMode) return;
    const hash = window.location.hash || '';
    const search = window.location.search || '';
    const match = hash.match(/token=([A-Za-z0-9_-]{24,128})/) || search.match(/(?:^\?|&)token=([A-Za-z0-9_-]{24,128})/);
    if (match) {
      const bootToken = match[1];
      // Immediately strip bootstrap token from URL bar & history
      window.history.replaceState(null, '', window.location.pathname);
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
      'Showing live public mainnet telemetry from the workspace monitor. Run blockchaincoinx.exe (or phoenix_bridge.py) locally on 127.0.0.1 for live wallet balances, labels, sending, staking, and ShadowSend.';
    $('sidebar-conn-state').textContent = 'Preview';
    $('nd-origin').textContent = window.location.origin;
    $('nd-datadir').textContent = 'Preview mode (no local datadir)';
    $('nd-session-mode').textContent = 'Workspace Static Preview (Read-Only)';
    const shutBtn = $('btn-safe-shutdown');
    if (shutBtn) shutBtn.hidden = true;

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
    if (state.shuttingDown) return;
    if (state.previewMode) {
      await refreshPreviewMainnet();
      return;
    }

    try {
      const [info, staking, txs, recvs, utxos, peers, groupings, metaResp] = await Promise.all([
        rpc('getinfo'),
        rpc('getstakinginfo').catch(() => null),
        rpc('listtransactions', ['', 200]).catch(() => []),
        rpc('listreceivedbyaddress', [0, true]).catch(() => []),
        rpc('listunspent', [0, 9999999]).catch(() => []),
        rpc('getpeerinfo').catch(() => []),
        rpc('listaddressgroupings').catch(() => []),
        apiPost('/api/meta', {}).catch(() => null),
      ]);

      state.connected = true;
      state.info = info || {};
      state.staking = staking || null;
      state.transactions = Array.isArray(txs) ? txs.slice().reverse() : [];
      state.receivedAddresses = Array.isArray(recvs) ? recvs : [];
      state.utxos = Array.isArray(utxos) ? utxos : [];
      state.peers = Array.isArray(peers) ? peers : [];

      if (metaResp && typeof metaResp === 'object') {
        state.meta = {
          datadir: typeof metaResp.datadir === 'string' ? metaResp.datadir : '',
          portable: Boolean(metaResp.portable),
          embedded: Boolean(metaResp.embedded),
        };
        if (metaResp.labels && typeof metaResp.labels === 'object') {
          state.labels = metaResp.labels;
        }
      }

      rebuildInternalAddressSet(groupings);

      $('connection-banner').hidden = true;
      renderAll();

      if (state.view === 'shadowsend') {
        refreshSmsg();
      }
    } catch (err) {
      if (state.shuttingDown) return;
      state.connected = false;
      $('sidebar-conn-state').textContent = 'Offline';
      $('connection-banner').hidden = false;
      $('connection-banner-title').textContent = 'Unable to reach local XCCX node';
      $('connection-banner-text').textContent =
        err instanceof Error
          ? err.message
          : 'Confirm blockchaincoinx is running and reopen the wallet via blockchaincoinx.exe.';
    }
  }

  async function refreshSmsg() {
    if (!state.connected || state.shuttingDown) return;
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
      state.smsg.keys.forEach((k) => {
        if (k && k.address) state.internalAddrs.add(String(k.address));
      });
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

    $('sidebar-conn-state').textContent = state.meta.portable ? 'Portable USB' : 'Connected';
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
    if (state.view === 'shadowsend') {
      renderShadowSend();
    }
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

      const addrTd = document.createElement('td');
      addrTd.appendChild(renderAddressButton(tx.address || '', false));
      tr.appendChild(addrTd);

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
        const lbl = getAddressLabel(tx.address || '');
        const hay = `${tx.address || ''} ${lbl} ${tx.txid || ''} ${tx.account || ''}`.toLowerCase();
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
    const lbl = getAddressLabel(address);
    $('qr-address-text').textContent = lbl ? `${lbl} · ${address}` : address;
    $('btn-copy-qr-addr').disabled = false;
  }

  function renderReceiveView() {
    const tbody = $('receive-tbody');
    clearNode(tbody);

    // Combine owned receiving addresses + any labeled external addresses so users can manage all labels in one place
    const rows = [];
    const seen = new Set();

    state.receivedAddresses.forEach((item) => {
      if (!item || !item.address) return;
      seen.add(item.address);
      rows.push({
        address: item.address,
        internal: true,
        amount: Number(item.amount || 0),
      });
    });

    Object.keys(state.labels || {}).forEach((addr) => {
      if (!addr || seen.has(addr)) return;
      seen.add(addr);
      rows.push({
        address: addr,
        internal: isInternalAddress(addr),
        amount: null,
      });
    });

    if (!rows.length) {
      const tr = document.createElement('tr');
      const td = el('td', 'empty-cell', 'No receiving addresses yet. Click New Address to create one.');
      td.colSpan = 4;
      tr.appendChild(td);
      tbody.appendChild(tr);
      return;
    }

    if (!state.selectedQrAddress && rows[0]?.address) {
      selectQrAddress(rows[0].address);
    }

    rows.forEach((item) => {
      const tr = document.createElement('tr');

      const addrTd = document.createElement('td');
      addrTd.appendChild(renderAddressButton(item.address, true));
      tr.appendChild(addrTd);

      tr.appendChild(
        el('td', item.internal ? 'status-ok' : 'meta-text', item.internal ? 'Internal' : 'External')
      );
      tr.appendChild(
        el('td', 'num mono tabular', item.amount === null ? '—' : fmtAmount(item.amount, 4))
      );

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
      const lbl = getAddressLabel(u.address || '');
      return `${u.address || ''} ${lbl} ${u.txid || ''}`.toLowerCase().includes(q);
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
      const addrTd = document.createElement('td');
      addrTd.appendChild(renderAddressButton(u.address || '', false));
      tr.appendChild(addrTd);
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

  function parseSmsgTimeMs(timeStr) {
    if (!timeStr || typeof timeStr !== 'string') return 0;
    const m = timeStr.match(/^(\d{4}-\d{2}-\d{2})[ T](\d{2}:\d{2}:\d{2})/);
    if (m) {
      const parsed = Date.parse(`${m[1]}T${m[2]}`);
      if (!Number.isNaN(parsed)) return parsed;
    }
    const fallback = Date.parse(timeStr);
    return Number.isNaN(fallback) ? 0 : fallback;
  }

  function hasReplyablePeer() {
    return (
      !state.smsgComposingNew &&
      Boolean(state.selectedSmsgPeer) &&
      state.selectedSmsgPeer !== 'Anonymous' &&
      state.selectedSmsgPeer !== 'Unknown'
    );
  }

  function peerDisplayTitle(peer) {
    if (!peer || peer === 'Anonymous' || peer === 'Unknown') return peer || 'Unknown';
    const lbl = getAddressLabel(peer);
    return lbl ? `${lbl} (${shortHash(peer, 8, 6)})` : shortHash(peer, 12, 8);
  }

  function syncSmsgComposerUi() {
    const recipientRow = $('smsg-recipient-row');
    const bodyInput = $('smsg-body');
    const labelPeerBtn = $('btn-smsg-label-peer');
    const replyMode = hasReplyablePeer();
    if (recipientRow) recipientRow.hidden = replyMode;
    if (labelPeerBtn) labelPeerBtn.hidden = !replyMode;
    if (bodyInput) {
      bodyInput.placeholder = replyMode
        ? `Reply to ${peerDisplayTitle(state.selectedSmsgPeer)} (Enter to send, Shift+Enter for new line)...`
        : 'Write encrypted ShadowSend message (Enter to send, Shift+Enter for new line)...';
    }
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
        const lbl = getAddressLabel(k.address);
        const opt = el('option', '', lbl ? `${lbl} · ${shortHash(k.address, 8, 6)}` : shortHash(k.address, 10, 8));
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

    // Group inbox + outbox by peer address and sort chronologically
    const byPeer = new Map();
    const pushMsg = (peer, item) => {
      const key = peer || 'Anonymous';
      if (!byPeer.has(key)) byPeer.set(key, []);
      byPeer.get(key).push(item);
    };

    state.smsg.inbox.forEach((m, idx) => {
      const timeStr = m.sent || m.received || '';
      pushMsg(m.from || 'Anonymous', {
        direction: 'in',
        peer: m.from || 'Anonymous',
        from: m.from || 'Anonymous',
        to: m.to || '',
        time: m.received || m.sent || '',
        ts: parseSmsgTimeMs(timeStr),
        seq: idx,
        text: formatSmsgText(m.text || ''),
      });
    });

    state.smsg.outbox.forEach((m, idx) => {
      const timeStr = m.sent || '';
      pushMsg(m.to || 'Unknown', {
        direction: 'out',
        peer: m.to || 'Unknown',
        from: m.from || '',
        to: m.to || '',
        time: timeStr,
        ts: parseSmsgTimeMs(timeStr),
        seq: 100000 + idx,
        text: formatSmsgText(m.text || ''),
      });
    });

    byPeer.forEach((msgs) => {
      msgs.sort((a, b) => (a.ts - b.ts) || (a.seq - b.seq));
    });

    const threadList = $('smsg-thread-list');
    clearNode(threadList);
    const peers = Array.from(byPeer.keys()).sort((a, b) => {
      const la = byPeer.get(a);
      const lb = byPeer.get(b);
      const ta = la && la.length ? la[la.length - 1].ts : 0;
      const tb = lb && lb.length ? lb[lb.length - 1].ts : 0;
      return tb - ta;
    });

    if (!peers.length) {
      state.selectedSmsgPeer = null;
      threadList.appendChild(
        el(
          'div',
          'empty-inline',
          state.smsg.locked ? 'Wallet is locked. Unlock to view encrypted messages.' : 'No encrypted messages yet.'
        )
      );
    } else {
      if (!state.smsgComposingNew && (!state.selectedSmsgPeer || !byPeer.has(state.selectedSmsgPeer))) {
        state.selectedSmsgPeer = peers[0];
      }
      peers.forEach((peer) => {
        const msgs = byPeer.get(peer) || [];
        const latest = msgs[msgs.length - 1];
        const isActive = !state.smsgComposingNew && peer === state.selectedSmsgPeer;
        const internal = isInternalAddress(peer);
        const lbl = getAddressLabel(peer);
        const btn = el('button', `thread-btn ${isActive ? 'is-active' : ''}`);
        btn.type = 'button';
        const titleEl = el(
          'div',
          `thread-addr ${internal ? 'status-ok' : ''}`,
          lbl ? `${lbl} · ${shortHash(peer, 8, 6)}` : peer
        );
        btn.appendChild(titleEl);
        btn.appendChild(el('div', 'thread-preview', latest ? latest.text : ''));
        btn.addEventListener('click', () => {
          state.smsgComposingNew = false;
          state.selectedSmsgPeer = peer;
          renderShadowSend();
          $('smsg-body').focus();
        });
        threadList.appendChild(btn);
      });
    }

    const stream = $('smsg-message-stream');
    clearNode(stream);
    const activeMsgs =
      !state.smsgComposingNew && state.selectedSmsgPeer ? byPeer.get(state.selectedSmsgPeer) || [] : [];
    $('smsg-active-peer').textContent = state.smsgComposingNew
      ? 'New Encrypted Conversation'
      : state.selectedSmsgPeer
        ? `Conversation · ${peerDisplayTitle(state.selectedSmsgPeer)}`
        : 'Encrypted Messages';

    if (state.smsgComposingNew) {
      stream.appendChild(
        el('div', 'empty-inline', 'Enter a recipient XCCX address below to start a new encrypted conversation.')
      );
    } else if (!activeMsgs.length) {
      stream.appendChild(el('div', 'empty-inline', 'Select a conversation or click New Chat to start one.'));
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

    syncSmsgComposerUi();
  }

  function renderNodeView() {
    const info = state.info || {};
    $('nd-version').textContent = info.version || '—';
    $('nd-proto').textContent = info.protocolversion !== undefined ? String(info.protocolversion) : '—';
    $('nd-wallet-ver').textContent = info.walletversion !== undefined ? String(info.walletversion) : '—';
    $('nd-supply').textContent =
      typeof info.moneysupply === 'number' ? `${fmtAmount(info.moneysupply, 2)} XCCX` : '—';
    $('nd-offset').textContent = info.timeoffset !== undefined ? `${info.timeoffset}s` : '—';
    $('nd-datadir').textContent = state.meta.datadir || '—';
    $('nd-origin').textContent = window.location.origin;

    const modeParts = [];
    modeParts.push(state.meta.embedded ? 'Embedded Daemon UI (Single Executable)' : 'Local Loopback Bridge');
    if (state.meta.portable) modeParts.push('Portable USB ./data');
    $('nd-session-mode').textContent = modeParts.join(' · ');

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

    // Safe USB Shutdown
    $('btn-safe-shutdown').addEventListener('click', () => {
      if (state.previewMode) return;
      openModal('modal-shutdown');
    });

    $('btn-confirm-shutdown').addEventListener('click', async () => {
      try {
        await apiPost('/api/shutdown', { confirm: true });
        state.shuttingDown = true;
        state.connected = false;
        if (state.pollTimer) {
          window.clearInterval(state.pollTimer);
          state.pollTimer = null;
        }
        closeModal('modal-shutdown');
        $('sidebar-conn-state').textContent = 'Stopped';
        $('connection-banner').hidden = false;
        $('connection-banner-title').textContent = 'Node Shutting Down Safely';
        $('connection-banner-text').textContent =
          'Graceful shutdown requested. Wait 5–10 seconds for blockchaincoinx to finish flushing wallet.dat and exit before unplugging a USB drive.';
        $('btn-retry-conn').hidden = true;
        $('btn-safe-shutdown').disabled = true;
        showToast('Safe shutdown initiated. Wait 5–10s before ejecting USB.', 'ok');
      } catch (err) {
        showToast(err instanceof Error ? err.message : 'Shutdown request failed.', 'err');
      }
    });

    // Address label editor
    $('form-label').addEventListener('submit', async (e) => {
      e.preventDefault();
      const addr = state.editingLabelAddr;
      if (!addr) return;
      const label = $('label-modal-input').value.trim();
      try {
        const res = await apiPost('/api/labels', { address: addr, label });
        if (res && res.labels && typeof res.labels === 'object') {
          state.labels = res.labels;
        } else if (label) {
          state.labels[addr] = label;
        } else {
          delete state.labels[addr];
        }
        closeModal('modal-label');
        showToast(label ? `Saved label "${label}".` : 'Cleared address label.', 'ok');
        renderAll();
        if (state.selectedQrAddress === addr) {
          selectQrAddress(addr);
        }
      } catch (err) {
        showToast(err instanceof Error ? err.message : 'Failed to save label.', 'err');
      }
    });

    $('btn-label-copy').addEventListener('click', () => {
      copyText(state.editingLabelAddr, 'address');
    });

    $('btn-smsg-label-peer').addEventListener('click', () => {
      if (hasReplyablePeer()) {
        openLabelModal(state.selectedSmsgPeer);
      }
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
          const lbl = getAddressLabel(addr);
          const lblText = lbl ? ` · Label: ${lbl}` : '';
          hint.textContent = res.ismine
            ? `Valid Internal XCCX address (belongs to your wallet)${lblText}.`
            : `Valid External XCCX address${lblText}.`;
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
      const lbl = getAddressLabel(address);
      $('confirm-send-addr').textContent = lbl ? `${lbl} (${address})` : address;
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
        const addr = String(await rpc('getnewaddress', label ? [label] : []));
        if (label) {
          await apiPost('/api/labels', { address: addr, label }).catch(() => null);
          state.labels[addr] = label;
        }
        state.internalAddrs.add(addr);
        $('new-addr-label').value = '';
        selectQrAddress(addr);
        showToast(`Created receiving address ${shortHash(addr, 12, 8)}.`, 'ok');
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

    $('btn-smsg-new').addEventListener('click', () => {
      state.smsgComposingNew = true;
      $('smsg-to-addr').value = '';
      renderShadowSend();
      $('smsg-to-addr').focus();
    });

    $('btn-smsg-lookup').addEventListener('click', async () => {
      const addr = (hasReplyablePeer() ? state.selectedSmsgPeer : $('smsg-to-addr').value).trim();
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

    $('smsg-body').addEventListener('keydown', (e) => {
      if (e.key === 'Enter' && !e.shiftKey) {
        e.preventDefault();
        $('form-smsg-send').requestSubmit();
      }
    });

    $('form-smsg-send').addEventListener('submit', async (e) => {
      e.preventDefault();
      const from = $('smsg-from-select').value;
      const to = (hasReplyablePeer() ? state.selectedSmsgPeer : $('smsg-to-addr').value).trim();
      const message = $('smsg-body').value;
      const anon = $('smsg-anon-toggle').checked;
      if (!to) {
        showToast('Enter a recipient XCCX address.', 'err');
        $('smsg-to-addr').focus();
        return;
      }
      if (!message.trim()) return;
      if (!anon && !from) {
        showToast('Select a local SMSG sending address or enable Anonymous.', 'err');
        return;
      }
      try {
        await apiPost('/api/smsg/send', { from, to, message, anon });
        $('smsg-body').value = '';
        state.smsgComposingNew = false;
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
