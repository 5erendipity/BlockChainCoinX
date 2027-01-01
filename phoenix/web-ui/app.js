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
    console: 'Console',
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
      requiresEncryption: true,
      bootstrapStatus: null,
    },
    labels: {},
    internalAddrs: new Set(),
    info: null,
    staking: null,
    blockIntervals: null,
    lastBlockTime: null,
    syncSamples: [],
    encryptionPromptDismissed: false,
    walletEncryptedPendingRestart: false,
    transactions: [],
    receivedAddresses: [],
    utxos: [],
    txTimeCache: {},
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
    utxoSort: 'maturity-desc',
    consoleTab: 'rpc',
    conf: {
      loaded: false,
      path: '',
      originalContent: '',
      dirty: false,
      canAutoRestart: true,
      pendingSaveBeforeRestart: false,
      previewContent:
        '# BlockChainCoinX (XCCX) PhoeniX Configuration\n' +
        '# Changes take effect after clicking Save & Safe Restart.\n\n' +
        'staking=1\n' +
        'listen=1\n' +
        'maxconnections=32\n' +
        'addnode=139.180.174.204:33110\n',
    },
    contextMenu: {
      address: '',
      txid: '',
    },
    selectedQrAddress: null,
    selectedSmsgPeer: null,
    smsgComposingNew: false,
    editingLabelAddr: null,
    pendingSend: null,
    coinControl: {
      selectedKeys: new Set(),
      draftKeys: new Set(),
      expandedAddresses: new Set(),
      expandedInitialized: false,
      viewMode: 'tree',
      changeAddress: '',
      search: '',
      sort: 'amount-desc',
    },
    pollTimer: null,
    previewScenario: 'syncing',
    previewTimer: null,
    previewTick: 0,
    previewLiveTip: 1997439,
    previewLivePosDiff: null,
    previewLivePowDiff: null,
    previewSubver: '/BlockChainCoinX:2.0.5/',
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

  function fmtEta(sec) {
    if (typeof sec !== 'number' || !Number.isFinite(sec) || sec < 0) return 'Estimating…';
    const rounded = Math.max(1, Math.round(sec));
    if (rounded < 60) return `~${rounded}s`;
    const mins = Math.floor(rounded / 60);
    const remSec = rounded % 60;
    if (mins < 60) return remSec > 0 ? `~${mins}m ${remSec}s` : `~${mins}m`;
    const hrs = Math.floor(mins / 60);
    const remMin = mins % 60;
    if (hrs < 48) return remMin > 0 ? `~${hrs}h ${remMin}m` : `~${hrs}h`;
    return `~${(hrs / 24).toFixed(1)}d`;
  }

  function fmtBytes(bytes) {
    if (typeof bytes !== 'number' || !Number.isFinite(bytes) || bytes < 0) return '—';
    if (bytes < 1024) return `${Math.round(bytes)} B`;
    if (bytes < 1024 * 1024) return `${(bytes / 1024).toFixed(1)} KB`;
    if (bytes < 1024 * 1024 * 1024) return `${(bytes / (1024 * 1024)).toFixed(1)} MB`;
    return `${(bytes / (1024 * 1024 * 1024)).toFixed(2)} GB`;
  }

  function evaluatePassphraseStrength(pass) {
    const val = String(pass || '');
    if (!val.length) return { score: 0, label: 'Enter at least 8 characters', cls: '' };
    if (val.length < 8) return { score: 1, label: 'Too short (min 8 characters)', cls: 'is-weak' };
    let classes = 0;
    if (/[a-z]/.test(val)) classes++;
    if (/[A-Z]/.test(val)) classes++;
    if (/[0-9]/.test(val)) classes++;
    if (/[^A-Za-z0-9]/.test(val)) classes++;

    let score = 1;
    if (val.length >= 16 && classes >= 3) score = 4;
    else if (val.length >= 12 && classes >= 3) score = 3;
    else if (val.length >= 10 && classes >= 2) score = 2;
    else if (val.length >= 14) score = 3;
    else if (classes >= 2) score = 2;

    if (score === 1) return { score: 1, label: 'Weak — add length or symbols', cls: 'is-weak' };
    if (score === 2) return { score: 2, label: 'Fair — longer passphrase advised', cls: 'is-fair' };
    if (score === 3) return { score: 3, label: 'Good passphrase strength', cls: 'is-good' };
    return { score: 4, label: 'Strong passphrase', cls: 'is-strong' };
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
    btn.dataset.copyAddress = address;
    btn.title = `${address} (${internal ? 'Internal wallet address' : 'External address'}) — Click to edit label · Right-click to copy`;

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
    if (viewName === 'console') {
      window.setTimeout(() => {
        const inp = $('console-input');
        if (inp) inp.focus();
      }, 25);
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

  /* ---- Sync Progress & Catch-Up ETA ---- */
  function recordSyncSample(blocks) {
    if (typeof blocks !== 'number' || !Number.isFinite(blocks) || blocks < 0) return;
    const now = Date.now();
    const samples = state.syncSamples;
    if (samples.length && blocks < samples[samples.length - 1].blocks) {
      samples.length = 0;
    }
    samples.push({ ts: now, blocks });
    while (samples.length > 14 || (samples.length > 2 && now - samples[0].ts > 120000)) {
      samples.shift();
    }
  }

  function computeSyncStatus() {
    const boot = state.meta && state.meta.bootstrapStatus;
    if (
      boot &&
      (boot.phase === 'downloading' ||
        boot.phase === 'verifying' ||
        boot.phase === 'extracting' ||
        boot.phase === 'p2p_fallback')
    ) {
      const stageMap = {
        downloading: 'Downloading WebWaL Chain Bootstrap',
        verifying: 'Verifying Bootstrap SHA-256 Checksum',
        extracting: 'Extracting Chaindata to Portable USB',
        p2p_fallback: 'P2P Fallback Sync (Bootstrap Unavailable)',
      };
      const sourceMap = {
        downloading: 'WebWaL HTTPS Bootstrap',
        verifying: 'Integrity Check',
        extracting: 'Safe Extraction (wallet.dat Untouched)',
        p2p_fallback: 'Direct P2P Sync',
      };
      const pct = typeof boot.percent === 'number' ? Math.max(0, Math.min(100, boot.percent)) : null;
      let detail = boot.message || '';
      if (!detail && boot.bytesDone !== null && boot.bytesTotal) {
        detail = `${fmtBytes(boot.bytesDone)} / ${fmtBytes(boot.bytesTotal)}`;
      } else if (!detail) {
        detail = 'Preparing local chaindata…';
      }
      return {
        active: true,
        indeterminate: pct === null,
        caution: boot.phase === 'p2p_fallback',
        stageTitle: stageMap[boot.phase] || 'Bootstrapping Chain',
        sourceLabel: sourceMap[boot.phase] || 'Bootstrap',
        detail,
        percent: pct,
        etaText: boot.etaSec !== null ? `ETA ${fmtEta(boot.etaSec)}` : 'Estimating ETA…',
        rateText:
          boot.bytesDone !== null && boot.bytesTotal
            ? `${fmtBytes(boot.bytesDone)} / ${fmtBytes(boot.bytesTotal)}`
            : boot.phase === 'verifying'
              ? 'Verifying archive integrity'
              : 'USB portable datadir',
        sidebarText: pct !== null ? `${pct.toFixed(0)}%` : 'Bootstrapping',
      };
    }

    if (!state.connected || !state.info) {
      return { active: false, sidebarText: '—' };
    }

    const localBlocks = Math.max(0, Number(state.info.blocks || 0));
    let maxPeerHeight = 0;
    state.peers.forEach((p) => {
      const h = Number((p && (p.synced_blocks || p.startingheight)) || 0);
      if (Number.isFinite(h) && h > maxPeerHeight) maxPeerHeight = h;
    });

    const nowSec = Date.now() / 1000;
    const lagSec =
      typeof state.lastBlockTime === 'number' && state.lastBlockTime > 0
        ? Math.max(0, nowSec - state.lastBlockTime)
        : 0;
    // BlockChainCoinX targets ~64s block spacing, but real PoW/PoS variance
    // regularly produces 3-10 min gaps between blocks. Only extrapolate a
    // wall-clock tip once the latest block is genuinely stale (> 15 min old).
    const estTipFromTime = lagSec > 900 ? localBlocks + Math.floor(lagSec / 64) : localBlocks;
    const targetHeight = Math.max(localBlocks, maxPeerHeight, estTipFromTime);
    const remaining = Math.max(0, targetHeight - localBlocks);

    const isSyncing = remaining > 2 || (state.lastBlockTime && lagSec > 900) || (localBlocks === 0 && state.connected);
    if (!isSyncing) {
      return {
        active: false,
        synced: true,
        percent: 100,
        sidebarText: 'Synced',
      };
    }

    const pct = targetHeight > 0 ? Math.max(0, Math.min(99.99, (localBlocks / targetHeight) * 100)) : 0;

    let blocksPerSec = 0;
    if (state.syncSamples.length >= 2) {
      const oldest = state.syncSamples[0];
      const newest = state.syncSamples[state.syncSamples.length - 1];
      const dtSec = (newest.ts - oldest.ts) / 1000;
      const dBlocks = newest.blocks - oldest.blocks;
      if (dtSec >= 1 && dBlocks > 0) {
        blocksPerSec = dBlocks / dtSec;
      }
    }

    let etaText = 'Estimating ETA…';
    if (blocksPerSec >= 0.05 && remaining > 0) {
      etaText = `ETA ${fmtEta(remaining / blocksPerSec)}`;
    } else if (state.peers.length === 0) {
      etaText = 'Waiting for peers…';
    }

    const rateParts = [];
    if (blocksPerSec >= 0.05) {
      rateParts.push(`${blocksPerSec.toFixed(1)} blk/s`);
    }
    if (lagSec > 120) {
      rateParts.push(`Tip behind by ${fmtDuration(lagSec)}`);
    }

    return {
      active: true,
      indeterminate: targetHeight === 0,
      caution: state.peers.length === 0,
      stageTitle: state.peers.length === 0 ? 'Connecting to XCCX Peers' : 'Catching Up to Network Tip',
      sourceLabel: state.peers.length > 0 ? `${state.peers.length} Peers Active` : 'Awaiting Peers',
      detail:
        targetHeight > 0
          ? `Block ${fmtInt(localBlocks)} / ${fmtInt(targetHeight)} · ${fmtInt(remaining)} blocks remaining`
          : 'Waiting for first block headers from network…',
      percent: pct,
      etaText,
      rateText: rateParts.length ? rateParts.join(' · ') : 'Measuring sync rate…',
      sidebarText: `${pct.toFixed(1)}%${blocksPerSec >= 0.05 && remaining > 0 ? ` · ${fmtEta(remaining / blocksPerSec)}` : ''}`,
    };
  }

  function renderSyncBanner() {
    const sync = computeSyncStatus();
    const card = $('sync-banner');
    const sidebarSync = $('sidebar-sync');

    if (sidebarSync) {
      sidebarSync.textContent = sync.sidebarText || '—';
      sidebarSync.className = `meta-value mono tabular ${sync.synced ? 'status-ok' : sync.active ? 'status-warn' : ''}`;
    }

    if (!card) return;
    if (!sync.active) {
      card.hidden = true;
      return;
    }

    card.hidden = false;
    card.classList.toggle('is-caution', Boolean(sync.caution));
    $('sync-stage-title').textContent = sync.stageTitle;
    $('sync-source-meta').textContent = sync.sourceLabel;
    $('sync-stage-detail').textContent = sync.detail;
    $('sync-pct').textContent = sync.percent !== null ? `${sync.percent.toFixed(2)}%` : 'Working…';
    $('sync-eta').textContent = sync.etaText;
    $('sync-rate-text').textContent = sync.rateText;

    const track = $('sync-progress-bar');
    const fill = $('sync-progress-fill');
    if (sync.indeterminate || sync.percent === null) {
      track.classList.add('is-indeterminate');
      track.removeAttribute('aria-valuenow');
      fill.style.width = '';
    } else {
      track.classList.remove('is-indeterminate');
      const clamped = Math.max(0, Math.min(100, sync.percent));
      track.setAttribute('aria-valuenow', clamped.toFixed(2));
      fill.style.width = `${clamped.toFixed(2)}%`;
    }
  }

  /* ---- First-Run Wallet Encryption & Staking Unlock ---- */
  const SUPPORTS_TEXT_SECURITY =
    typeof window !== 'undefined' &&
    window.CSS &&
    typeof window.CSS.supports === 'function' &&
    window.CSS.supports('-webkit-text-security', 'disc');

  function setSecretMasked(inputEl, masked) {
    if (!inputEl) return;
    if (SUPPORTS_TEXT_SECURITY) {
      inputEl.type = 'text';
      inputEl.classList.toggle('secret-revealed', !masked);
    } else {
      inputEl.type = masked ? 'password' : 'text';
    }
  }

  function isSecretMasked(inputEl) {
    if (!inputEl) return true;
    if (SUPPORTS_TEXT_SECURITY) {
      return !inputEl.classList.contains('secret-revealed');
    }
    return inputEl.type === 'password';
  }

  function clearEncryptInputs() {
    const p1 = $('encrypt-passphrase');
    const p2 = $('encrypt-passphrase-confirm');
    const ack = $('encrypt-ack');
    if (p1) {
      p1.value = '';
      setSecretMasked(p1, true);
    }
    if (p2) {
      p2.value = '';
      setSecretMasked(p2, true);
    }
    if (ack) ack.checked = false;
    const visBtn = $('btn-toggle-encrypt-vis');
    if (visBtn) visBtn.textContent = 'Show';
    updateEncryptFormState();
  }

  function updateEncryptFormState() {
    const p1 = $('encrypt-passphrase') ? $('encrypt-passphrase').value : '';
    const p2 = $('encrypt-passphrase-confirm') ? $('encrypt-passphrase-confirm').value : '';
    const ack = $('encrypt-ack') ? $('encrypt-ack').checked : false;

    const strength = evaluatePassphraseStrength(p1);
    const bars = document.querySelectorAll('#encrypt-strength-bars .strength-seg');
    bars.forEach((seg, idx) => {
      seg.className = 'strength-seg';
      if (idx < strength.score && strength.cls) {
        seg.classList.add(strength.cls);
      }
    });
    const strengthLabel = $('encrypt-strength-label');
    if (strengthLabel) {
      strengthLabel.textContent = strength.label;
      strengthLabel.className = `strength-label ${
        strength.score >= 3 ? 'status-ok' : strength.score === 2 ? 'status-caution' : strength.score === 1 ? 'status-err' : ''
      }`;
    }

    const matchHint = $('encrypt-match-hint');
    const matches = p1.length >= 8 && p1 === p2;
    if (matchHint) {
      if (!p2.length) {
        matchHint.textContent = 'Passphrases must match exactly.';
        matchHint.className = 'field-hint';
      } else if (p1 === p2 && p1.length >= 8) {
        matchHint.textContent = 'Passphrases match.';
        matchHint.className = 'field-hint status-ok';
      } else if (p1 === p2) {
        matchHint.textContent = 'Passphrases match, but must be at least 8 characters.';
        matchHint.className = 'field-hint status-caution';
      } else {
        matchHint.textContent = 'Passphrases do not match.';
        matchHint.className = 'field-hint status-err';
      }
    }

    const submitBtn = $('btn-encrypt-submit');
    if (submitBtn) {
      submitBtn.disabled = !(matches && ack && p1.length <= 256);
    }
  }

  function openEncryptModal() {
    clearEncryptInputs();
    $('encrypt-form-step').hidden = false;
    $('encrypt-success-step').hidden = true;
    openModal('modal-encrypt-wallet');
    window.setTimeout(() => {
      const inp = $('encrypt-passphrase');
      if (inp) inp.focus();
    }, 30);
  }

  function closeEncryptModal(markDismissed) {
    clearEncryptInputs();
    closeModal('modal-encrypt-wallet');
    if (markDismissed) {
      state.encryptionPromptDismissed = true;
    }
  }

  function openStakingUnlockModal() {
    const up = $('unlock-passphrase');
    if (up) {
      up.value = '';
      setSecretMasked(up, true);
    }
    if ($('unlock-staking-only')) $('unlock-staking-only').checked = true;
    if ($('unlock-timeout')) $('unlock-timeout').value = '31536000';
    openModal('modal-unlock');
    window.setTimeout(() => {
      const inp = $('unlock-passphrase');
      if (inp) inp.focus();
    }, 30);
  }

  /* ---- Interactive Preview Mode Simulator (?preview=1) ---- */
  function stopPreviewTimer() {
    if (state.previewTimer) {
      window.clearInterval(state.previewTimer);
      state.previewTimer = null;
    }
  }

  function buildPreviewState(scenario) {
    const tip = state.previewLiveTip || 1997439;
    const posDiff = typeof state.previewLivePosDiff === 'number' ? state.previewLivePosDiff : 2.509288;
    const powDiff = typeof state.previewLivePowDiff === 'number' ? state.previewLivePowDiff : 18.578272;
    const nowSec = Math.floor(Date.now() / 1000);

    state.connected = true;
    state.meta = {
      datadir: 'E:\\PhoeniX\\data (Encrypted USB Preview)',
      portable: true,
      embedded: false,
      requiresEncryption: true,
      bootstrapStatus: null,
    };
    state.labels = {
      BPhxVaultMain11111111111111111111111: 'Cold Storage Vault',
      BWebWaLSeedNode222222222222222222222: 'WebWaL Seed Node',
    };
    state.receivedAddresses = [
      { address: 'BPhxVaultMain11111111111111111111111', account: 'Cold Storage Vault', amount: 22500.0 },
      { address: 'BStakingSplit33333333333333333333333', account: '', amount: 2512.5 },
    ];
    state.utxos = [
      { address: 'BPhxVaultMain11111111111111111111111', txid: 'a4f1e29d0b1c8844aa2299cc77110055aa44332211ffeeddccbbaa9988776655', vout: 0, confirmations: 4820, blocktime: nowSec - 86400 * 3, amount: 12500.0 },
      { address: 'BPhxVaultMain11111111111111111111111', txid: 'b8c2d41e9a3f7712bb3388dd66221144bb55443322eeddccbbaa998877665544', vout: 1, confirmations: 4105, blocktime: nowSec - 86400 * 2 - 43200, amount: 10000.0 },
      { address: 'BStakingSplit33333333333333333333333', txid: 'd9e4f50112ab6677cc4499ee55332211cc66554433ddccbbaa99887766554433', vout: 0, confirmations: 312, blocktime: nowSec - 37440, amount: 2500.0 },
      { address: 'BStakingSplit33333333333333333333333', txid: 'e1f2a30456cd7788dd5500ff44221100dd77665544ccbbaa9988776655443322', vout: 2, confirmations: 18, blocktime: nowSec - 2160, amount: 12.5 },
    ];
    state.transactions = [
      { category: 'receive', address: 'BPhxVaultMain11111111111111111111111', txid: '0a1b2c3d44556677889900aabbccddeeff11223344556677889900aabbccddee', time: nowSec - 18, confirmations: 0, amount: 50.0 },
      { category: 'receive', address: 'BPhxVaultMain11111111111111111111111', txid: 'f9e8d7c6554433221100aabbccddeeff00112233445566778899aabbccddeeff', time: nowSec - 110, confirmations: 2, amount: 125.0 },
      { category: 'immature', address: 'BPhxVaultMain11111111111111111111111', txid: 'e1f2a30456cd7788dd5500ff44221100dd77665544ccbbaa9988776655443322', time: nowSec - 2160, blocktime: nowSec - 2160, confirmations: 42, amount: 12.5, generated: true },
      { category: 'generate', address: 'BPhxVaultMain11111111111111111111111', txid: 'c1d2e3f400112233445566778899aabbccddeeff00112233445566778899aabb', time: nowSec - 7200, blocktime: nowSec - 7200, confirmations: 112, amount: 12.5, generated: true },
      { category: 'receive', address: 'BPhxVaultMain11111111111111111111111', txid: 'a4f1e29d0b1c8844aa2299cc77110055aa44332211ffeeddccbbaa9988776655', time: nowSec - 86400 * 3, blocktime: nowSec - 86400 * 3, confirmations: 4820, amount: 12500.0 },
    ];
    state.peers = [
      { addr: '149.28.44.101:33110', subver: state.previewSubver, startingheight: tip, inbound: false },
      { addr: '45.77.118.22:33110', subver: state.previewSubver, startingheight: tip, inbound: false },
      { addr: '108.61.201.84:33110', subver: state.previewSubver, startingheight: tip - 1, inbound: false },
    ];
    rebuildInternalAddressSet([]);

    const baseInfo = {
      version: state.previewSubver.replace(/\//g, '') || 'v2.0.5-green',
      protocolversion: 60015,
      walletversion: 60000,
      balance: 25012.5,
      stake: 0,
      newmint: 0,
      blocks: tip,
      timeoffset: 0,
      moneysupply: 18425190.42,
      connections: 3,
      paytxfee: 0.0001,
      difficulty: {
        'proof-of-work': powDiff,
        'proof-of-stake': posDiff,
      },
      unlocked_until: 0,
    };

    state.staking = {
      enabled: true,
      staking: false,
      weight: 250000000,
      netstakeweight: 4120000000,
      expectedtime: 14400,
      'search-interval': 1,
    };

    if (scenario === 'syncing') {
      const startBehind = 2840;
      const gained = Math.min(startBehind, state.previewTick * 18);
      const curHeight = tip - startBehind + gained;
      baseInfo.blocks = curHeight;
      state.lastBlockTime = nowSec - (tip - curHeight) * 64;
      recordSyncSample(curHeight);
    } else if (scenario === 'bootstrap') {
      const tickMod = state.previewTick % 45;
      let boot;
      if (tickMod < 24) {
        const pct = Math.min(99, 34 + tickMod * 2.7);
        const total = 1580 * 1024 * 1024;
        const done = (pct / 100) * total;
        boot = {
          phase: 'downloading',
          percent: pct,
          bytesDone: done,
          bytesTotal: total,
          etaSec: Math.max(5, Math.round((100 - pct) * 1.4)),
          message: `Downloading snapshot from WebWaL (${fmtBytes(done)} / ${fmtBytes(total)})`,
        };
      } else if (tickMod < 31) {
        boot = {
          phase: 'verifying',
          percent: null,
          bytesDone: null,
          bytesTotal: null,
          etaSec: 12,
          message: 'Validating SHA-256 checksum against signed WebWaL manifest…',
        };
      } else {
        const pct = Math.min(99, (tickMod - 31) * 7.2 + 8);
        boot = {
          phase: 'extracting',
          percent: pct,
          bytesDone: null,
          bytesTotal: null,
          etaSec: Math.max(4, Math.round((100 - pct) * 0.4)),
          message: 'Extracting blk0001.dat & txleveldb into ./xccx-phoenix (existing wallet.dat untouched)',
        };
      }
      state.meta.bootstrapStatus = boot;
      baseInfo.blocks = Math.max(0, tip - 18500);
      state.lastBlockTime = nowSec - 18500 * 64;
    } else if (scenario === 'unencrypted') {
      delete baseInfo.unlocked_until;
      baseInfo.balance = 0;
      state.utxos = [];
      state.transactions = [];
      state.lastBlockTime = nowSec - 32;
    } else {
      // synced (encrypted & locked)
      state.lastBlockTime = nowSec - 32;
    }

    state.info = baseInfo;
    // Deterministic 1h preview block intervals for the static UI preview only
    const previewTipH = baseInfo.blocks || 1997439;
    const previewNowSec = Math.floor(Date.now() / 1000);
    const pattern = [
      48, 62, 54, 71, 66, 44, 59, 63, 78, 52, 61, 49, 68, 55, 134, 60, 58, 65,
      47, 72, 64, 51, 69, 57, 62, 43, 66, 74, 59, 53, 61, 67, 48, 142, 63, 55,
      58, 70, 64, 46, 73, 59, 62, 52, 68, 57, 61, 49, 65, 56, 63, 75, 51, 60, 69, 45,
    ];
    let cursorT = previewNowSec;
    const prevList = [];
    for (let i = pattern.length - 1; i >= 0; i -= 1) {
      const dt = pattern[i];
      prevList.unshift({
        h: previewTipH - (pattern.length - 1 - i),
        t: cursorT,
        dt,
        pos: i % 9 !== 0,
      });
      cursorT -= dt;
    }
    const sum = prevList.reduce((acc, x) => acc + x.dt, 0);
    state.blockIntervals = {
      targetSec: 64,
      windowSec: 3600,
      tipHeight: previewTipH,
      tipTime: previewNowSec,
      count: prevList.length,
      avgSec: sum / prevList.length,
      minSec: Math.min(...prevList.map((x) => x.dt)),
      maxSec: Math.max(...prevList.map((x) => x.dt)),
      intervals: prevList,
    };
  }

  function applyPreviewScenario(scenario, openEncryptNow) {
    state.previewScenario = scenario;
    state.previewTick = 0;
    state.syncSamples = [];
    state.walletEncryptedPendingRestart = false;
    state.encryptionPromptDismissed = !openEncryptNow;

    document.querySelectorAll('#preview-scenario-group .seg-btn').forEach((btn) => {
      btn.classList.toggle('is-active', btn.dataset.previewScenario === scenario);
    });

    stopPreviewTimer();
    buildPreviewState(scenario);
    renderAll();

    if (scenario === 'syncing' || scenario === 'bootstrap') {
      if (scenario === 'syncing') {
        // Seed an initial point slightly earlier so ETA shows immediately
        const cur = state.info ? state.info.blocks : 0;
        state.syncSamples = [
          { ts: Date.now() - 4000, blocks: Math.max(0, cur - 68) },
          { ts: Date.now(), blocks: cur },
        ];
        renderSyncBanner();
      }
      state.previewTimer = window.setInterval(() => {
        state.previewTick += 1;
        buildPreviewState(state.previewScenario);
        renderAll();
      }, 1500);
    }

    if (scenario === 'unencrypted' && openEncryptNow) {
      openEncryptModal();
    } else {
      closeModal('modal-encrypt-wallet');
    }
  }

  /* ---- Data Refresh ---- */
  async function refreshPreviewMainnet() {
    const simBar = $('preview-sim-bar');
    if (simBar) simBar.hidden = false;
    $('connection-banner').hidden = true;
    $('nd-origin').textContent = window.location.origin;
    const shutBtn = $('btn-safe-shutdown');
    if (shutBtn) shutBtn.hidden = true;

    try {
      const res = await fetch('/api/monitor/snapshot');
      if (res.ok) {
        const snap = await res.json();
        const webwal = snap && snap.servers ? snap.servers.webwal : null;
        const height =
          (webwal && webwal.p2p && typeof webwal.p2p.startHeight === 'number' && webwal.p2p.startHeight) ||
          (snap && snap.network && typeof snap.network.blockCount === 'number' && snap.network.blockCount) ||
          null;
        if (typeof height === 'number' && height > 0) {
          state.previewLiveTip = height;
        }
        if (webwal && webwal.p2p && webwal.p2p.subver) {
          state.previewSubver = webwal.p2p.subver;
        }
        if (snap && snap.network && typeof snap.network.posDifficulty === 'number') {
          state.previewLivePosDiff = snap.network.posDifficulty;
        }
        if (snap && snap.network && typeof snap.network.powDifficulty === 'number') {
          state.previewLivePowDiff = snap.network.powDifficulty;
        }
      }
    } catch {
      // Fall back to default mainnet snapshot figures
    }

    applyPreviewScenario(state.previewScenario || 'syncing', false);
  }

  async function refreshAll() {
    if (state.shuttingDown || state.walletEncryptedPendingRestart) return;
    if (state.previewMode) {
      await refreshPreviewMainnet();
      return;
    }

    // Fetch /api/meta independently so bootstrapStatus renders even while daemon RPC is offline/starting
    const metaPromise = apiPost('/api/meta', {}).catch(() => null);

    try {
      const [info, staking, txs, recvs, utxos, peers, groupings, metaResp, bestHash] = await Promise.all([
        rpc('getinfo'),
        rpc('getstakinginfo').catch(() => null),
        rpc('listtransactions', ['', 200]).catch(() => []),
        rpc('listreceivedbyaddress', [0, true]).catch(() => []),
        rpc('listunspent', [0, 9999999]).catch(() => []),
        rpc('getpeerinfo').catch(() => []),
        rpc('listaddressgroupings').catch(() => []),
        metaPromise,
        rpc('getbestblockhash').catch(() => null),
      ]);

      let lastBlockTime = state.lastBlockTime;
      if (typeof bestHash === 'string' && bestHash.length >= 32) {
        const tipBlock = await rpc('getblock', [bestHash]).catch(() => null);
        if (tipBlock && typeof tipBlock.time === 'number') {
          lastBlockTime = tipBlock.time;
        }
      }

      state.connected = true;
      state.info = info || {};
      state.staking = staking || null;
      state.lastBlockTime = lastBlockTime;
      state.transactions = Array.isArray(txs) ? txs.slice().reverse() : [];
      state.receivedAddresses = Array.isArray(recvs) ? recvs : [];
      state.utxos = Array.isArray(utxos) ? utxos : [];
      state.peers = Array.isArray(peers) ? peers : [];
      indexTxTimestampsFromList(state.transactions);
      await hydrateMissingYoungUtxoTimes(state.utxos);
      pruneStaleCoinControlSelection();

      if (typeof state.info.blocks === 'number') {
        recordSyncSample(state.info.blocks);
      }

      applyMetaResponse(metaResp);
      rebuildInternalAddressSet(groupings);

      $('connection-banner').hidden = true;
      renderAll();

      if (state.view === 'shadowsend') {
        refreshSmsg();
      }
    } catch (err) {
      if (state.shuttingDown || state.walletEncryptedPendingRestart) return;
      const metaResp = await metaPromise;
      applyMetaResponse(metaResp);
      state.connected = false;
      $('sidebar-conn-state').textContent = 'Offline';
      renderSyncBanner();
      $('connection-banner').hidden = false;
      $('connection-banner-title').textContent = 'Unable to reach local XCCX node';
      $('connection-banner-text').textContent =
        err instanceof Error
          ? err.message
          : 'Confirm blockchaincoinx is running and reopen the wallet via blockchaincoinx.exe.';
    }
  }

  function applyMetaResponse(metaResp) {
    if (!metaResp || typeof metaResp !== 'object') return;
    state.meta = {
      datadir: typeof metaResp.datadir === 'string' ? metaResp.datadir : '',
      portable: Boolean(metaResp.portable),
      embedded: Boolean(metaResp.embedded),
      requiresEncryption: metaResp.requiresEncryption !== false,
      bootstrapStatus: metaResp.bootstrapStatus || null,
    };
    if (metaResp.labels && typeof metaResp.labels === 'object') {
      state.labels = metaResp.labels;
    }
    if (metaResp.blockIntervals && typeof metaResp.blockIntervals === 'object') {
      state.blockIntervals = metaResp.blockIntervals;
    }
  }

  /* ---- Coin Control & Time-Based Stake Age Helpers ---- */
  const COIN_SATS = 100000000;
  const MIN_TX_FEE_SATS = 1000000; // 0.01 XCCX (src/main.h MIN_TX_FEE)
  const DUST_CHANGE_SATS = 1000000; // 0.01 XCCX (src/main.cpp CENT dust threshold)
  const STAKE_MIN_AGE_SEC = 3600; // 1 hour (src/main.cpp: unsigned int nStakeMinAge = 1 * 60 * 60)
  const TARGET_BLOCK_SPACING_SEC = 120; // 2 minutes (src/main.cpp: unsigned int nTargetSpacing = 2 * 60)

  function indexTxTimestampsFromList(txList) {
    if (!Array.isArray(txList)) return;
    txList.forEach((tx) => {
      if (!tx || typeof tx.txid !== 'string' || !tx.txid) return;
      const ts = Number(tx.blocktime || tx.time || 0);
      if (ts > 0) {
        state.txTimeCache[tx.txid] = ts;
      }
    });
  }

  async function hydrateMissingYoungUtxoTimes(utxoList) {
    if (state.previewMode || !Array.isArray(utxoList) || !utxoList.length) return;
    const missing = [];
    const seen = new Set();
    for (let i = 0; i < utxoList.length; i += 1) {
      const u = utxoList[i];
      if (!u || !u.txid) continue;
      const confs = Number(u.confirmations || 0);
      if (confs <= 0 || confs > 120) continue;
      if (u.blocktime || u.time || state.txTimeCache[u.txid] || seen.has(u.txid)) continue;
      seen.add(u.txid);
      missing.push(u.txid);
      if (missing.length >= 12) break;
    }
    if (!missing.length) return;
    await Promise.all(
      missing.map(async (txid) => {
        const detail = await rpc('gettransaction', [txid]).catch(() => null);
        if (!detail || typeof detail !== 'object') return;
        const ts = Number(detail.blocktime || detail.time || 0);
        if (ts > 0) {
          state.txTimeCache[txid] = ts;
        }
      })
    );
  }

  function fmtShortAge(sec) {
    const s = Math.max(0, Math.floor(Number(sec || 0)));
    if (s < 60) return `${s}s`;
    const mins = Math.floor(s / 60);
    if (mins < 60) return `${mins}m`;
    const hrs = Math.floor(mins / 60);
    const remM = mins % 60;
    if (hrs < 24) return remM > 0 ? `${hrs}h ${remM}m` : `${hrs}h`;
    const days = Math.floor(hrs / 24);
    const remH = hrs % 24;
    return remH > 0 ? `${days}d ${remH}h` : `${days}d`;
  }

  function getUtxoStakeMaturity(u, nowSec) {
    const confs = Math.max(0, Number(u && u.confirmations ? u.confirmations : 0));
    if (confs <= 0) {
      return {
        unconfirmed: true,
        mature: false,
        progress: 0,
        target: STAKE_MIN_AGE_SEC,
        label: 'Unconfirmed',
        statusClass: 'status-caution',
        tooltip: 'Unconfirmed — requires confirmation + 60m min stake age',
      };
    }

    const now = typeof nowSec === 'number' ? nowSec : Math.floor(Date.now() / 1000);
    const txTime = Number(
      (u && (u.blocktime || u.time)) ||
        (u && u.txid && state.txTimeCache[u.txid]) ||
        0
    );

    if (txTime > 0) {
      const ageSec = Math.max(0, now - txTime);
      const mature = ageSec >= STAKE_MIN_AGE_SEC;
      const remMin = Math.max(1, Math.ceil((STAKE_MIN_AGE_SEC - ageSec) / 60));
      const ageMin = Math.floor(ageSec / 60);
      return {
        unconfirmed: false,
        mature,
        progress: ageSec,
        target: STAKE_MIN_AGE_SEC,
        label: mature ? 'Stake-ready' : `Maturing (${remMin}m)`,
        statusClass: mature ? 'status-ok' : 'status-warn',
        tooltip: mature
          ? `Stake-ready · age ${fmtShortAge(ageSec)} (${fmtInt(confs)} confs)`
          : `Maturing for staking · ${ageMin}m / 60m min stake age (${remMin}m left, ${fmtInt(confs)} confs)`,
      };
    }

    // Fallback when historical tx isn't in recent listtransactions (nTargetSpacing = 2m -> ~30 blocks = 60m)
    const estAgeSec = confs * TARGET_BLOCK_SPACING_SEC;
    const mature = estAgeSec >= STAKE_MIN_AGE_SEC;
    const remMin = Math.max(1, Math.ceil((STAKE_MIN_AGE_SEC - estAgeSec) / 60));
    const estMin = Math.floor(estAgeSec / 60);
    return {
      unconfirmed: false,
      mature,
      progress: estAgeSec,
      target: STAKE_MIN_AGE_SEC,
      label: mature ? 'Stake-ready' : `Maturing (~${remMin}m)`,
      statusClass: mature ? 'status-ok' : 'status-warn',
      tooltip: mature
        ? `Stake-ready (~${fmtShortAge(estAgeSec)}, ${fmtInt(confs)} confs)`
        : `Maturing for staking (~${estMin}m / 60m est. at 2m blocks, ${fmtInt(confs)} confs)`,
    };
  }

  function toSats(val) {
    const n = Number(val);
    if (!Number.isFinite(n) || n <= 0) return 0;
    return Math.round(n * COIN_SATS);
  }

  function fromSats(sats) {
    return Number((sats / COIN_SATS).toFixed(8));
  }

  function utxoOutpointKey(u) {
    return `${u && u.txid ? String(u.txid) : ''}:${u && u.vout !== undefined ? u.vout : ''}`;
  }

  function getBaseFeePerKbSats() {
    const payFee = state.info && typeof state.info.paytxfee === 'number' ? toSats(state.info.paytxfee) : 0;
    return Math.max(MIN_TX_FEE_SATS, payFee);
  }

  function estimateTxBytes(inputCount, outputCount) {
    if (inputCount <= 0) return 0;
    // XCCX CTransaction: 4B version + 4B nTime + varint vin + varint vout + 4B locktime (~14B)
    // + ~148B per P2PKH input + ~34B per P2PKH output
    return 14 + inputCount * 148 + Math.max(1, outputCount) * 34;
  }

  function computeMinFeeSatsForBytes(bytes) {
    if (bytes <= 0) return 0;
    return (1 + Math.floor(bytes / 1000)) * getBaseFeePerKbSats();
  }

  function getSelectedUtxosFromSet(keySet) {
    if (!keySet || keySet.size === 0) return [];
    const byKey = new Map();
    state.utxos.forEach((u) => {
      if (u && u.txid) byKey.set(utxoOutpointKey(u), u);
    });
    const list = [];
    keySet.forEach((k) => {
      const hit = byKey.get(k);
      if (hit) list.push(hit);
    });
    return list;
  }

  function computeCoinControlPlan(keySet, sendAmountXccx) {
    const utxos = getSelectedUtxosFromSet(keySet);
    const totalSats = utxos.reduce((acc, u) => acc + toSats(u.amount), 0);
    const sendSats = toSats(sendAmountXccx);
    if (!utxos.length) {
      return {
        utxos,
        totalSats: 0,
        sendSats,
        estBytes: 0,
        feeSats: 0,
        maxSendSats: 0,
        changeSats: 0,
        dustAbsorbedSats: 0,
        insufficient: false,
      };
    }

    // Estimate 1-output fee for Max Sendable (no change output)
    const bytes1Out = estimateTxBytes(utxos.length, 1);
    const fee1Out = computeMinFeeSatsForBytes(bytes1Out);
    const maxSendSats = Math.max(0, totalSats - fee1Out);

    if (sendSats <= 0) {
      return {
        utxos,
        totalSats,
        sendSats: 0,
        estBytes: bytes1Out,
        feeSats: fee1Out,
        maxSendSats,
        changeSats: 0,
        dustAbsorbedSats: 0,
        insufficient: false,
      };
    }

    // First test with 2 outputs (recipient + change)
    const bytes2Out = estimateTxBytes(utxos.length, 2);
    const fee2Out = computeMinFeeSatsForBytes(bytes2Out);
    const rawChange2 = totalSats - sendSats - fee2Out;

    if (rawChange2 >= DUST_CHANGE_SATS) {
      return {
        utxos,
        totalSats,
        sendSats,
        estBytes: bytes2Out,
        feeSats: fee2Out,
        maxSendSats,
        changeSats: rawChange2,
        dustAbsorbedSats: 0,
        insufficient: false,
      };
    }

    // No viable change output; check 1-output fee (any remaining dust < 0.01 XCCX absorbed into fee)
    const rem1 = totalSats - sendSats - fee1Out;
    if (rem1 < 0) {
      return {
        utxos,
        totalSats,
        sendSats,
        estBytes: bytes1Out,
        feeSats: fee1Out,
        maxSendSats,
        changeSats: 0,
        dustAbsorbedSats: 0,
        insufficient: true,
      };
    }

    return {
      utxos,
      totalSats,
      sendSats,
      estBytes: bytes1Out,
      feeSats: fee1Out + rem1,
      maxSendSats,
      changeSats: 0,
      dustAbsorbedSats: rem1,
      insufficient: false,
    };
  }

  function pruneStaleCoinControlSelection() {
    if (!state.coinControl || state.coinControl.selectedKeys.size === 0) return;
    const valid = new Set(state.utxos.map((u) => utxoOutpointKey(u)));
    Array.from(state.coinControl.selectedKeys).forEach((k) => {
      if (!valid.has(k)) state.coinControl.selectedKeys.delete(k);
    });
  }

  function renderSendCoinControlSummary() {
    const btn = $('btn-open-coin-control');
    const box = $('send-cc-summary');
    const modeHint = $('send-mode-hint');
    if (!btn || !box) return;

    const cc = state.coinControl;
    const sendAmt = $('send-amount') ? Number($('send-amount').value) : 0;
    const plan = computeCoinControlPlan(cc.selectedKeys, sendAmt);
    const active = plan.utxos.length > 0;

    btn.classList.toggle('is-active', active);
    btn.textContent = active
      ? `Coin Control (${plan.utxos.length} UTXO${plan.utxos.length === 1 ? '' : 's'})`
      : 'Coin Control…';

    box.hidden = !active;
    if (modeHint) {
      clearNode(modeHint);
      if (active) {
        modeHint.appendChild(document.createTextNode('Coin Control raw tx signed locally via '));
        modeHint.appendChild(el('code', '', '127.0.0.1'));
        modeHint.appendChild(document.createTextNode(' RPC'));
      } else {
        modeHint.appendChild(document.createTextNode('Broadcasts via local '));
        modeHint.appendChild(el('code', '', '127.0.0.1'));
        modeHint.appendChild(document.createTextNode(' RPC'));
      }
    }

    if (!active) return;

    $('send-cc-count').textContent = `${plan.utxos.length} UTXO${plan.utxos.length === 1 ? '' : 's'} · ~${plan.estBytes} B`;
    $('send-cc-total').textContent = `${fmtAmount(fromSats(plan.totalSats), 8)} XCCX`;
    $('send-cc-fee').textContent = `${fmtAmount(fromSats(plan.feeSats), 8)} XCCX`;
    $('send-cc-after-fee').textContent = `${fmtAmount(fromSats(plan.maxSendSats), 8)} XCCX`;

    const changeEl = $('send-cc-change');
    if (plan.insufficient) {
      changeEl.textContent = 'Insufficient selected';
      changeEl.className = 'status-err';
    } else if (plan.sendSats <= 0) {
      changeEl.textContent = 'Enter amount';
      changeEl.className = '';
    } else if (plan.changeSats > 0) {
      changeEl.textContent = `${fmtAmount(fromSats(plan.changeSats), 8)} XCCX`;
      changeEl.className = 'status-ok';
    } else if (plan.dustAbsorbedSats > 0) {
      changeEl.textContent = `0 (+${fmtAmount(fromSats(plan.dustAbsorbedSats), 8)} dust→fee)`;
      changeEl.className = 'status-caution';
    } else {
      changeEl.textContent = '0.00000000 XCCX (exact)';
      changeEl.className = 'status-ok';
    }

    const changeAddrRow = $('send-cc-change-addr-row');
    if (changeAddrRow) {
      const ca = (cc.changeAddress || '').trim();
      changeAddrRow.hidden = !ca;
      if (ca) {
        const elAddr = $('send-cc-change-addr');
        elAddr.textContent = ca;
        elAddr.dataset.copyAddress = ca;
      }
    }
  }

  function getUtxoTimestamp(u) {
    if (!u) return 0;
    return Number(u.blocktime || u.time || (u.txid && state.txTimeCache[u.txid]) || 0);
  }

  function compareUtxosBySort(a, b, sortMode, nowSec) {
    const amtA = Number(a.amount || 0);
    const amtB = Number(b.amount || 0);
    const confA = Number(a.confirmations || 0);
    const confB = Number(b.confirmations || 0);
    if (sortMode === 'maturity-desc' || sortMode === 'maturity-asc') {
      const mA = getUtxoStakeMaturity(a, nowSec);
      const mB = getUtxoStakeMaturity(b, nowSec);
      const tierA = mA.mature ? 2 : mA.unconfirmed ? 0 : 1;
      const tierB = mB.mature ? 2 : mB.unconfirmed ? 0 : 1;
      const dir = sortMode === 'maturity-asc' ? 1 : -1;
      if (tierA !== tierB) return (tierA - tierB) * dir;
      if (mA.progress !== mB.progress) return (mA.progress - mB.progress) * dir;
      if (confA !== confB) return (confA - confB) * dir;
      return amtB - amtA;
    }
    if (sortMode === 'amount-asc') return amtA - amtB || confB - confA;
    if (sortMode === 'confs-desc') return confB - confA || amtB - amtA;
    if (sortMode === 'confs-asc') return confA - confB || amtB - amtA;
    return amtB - amtA || confB - confA;
  }

  function getFilteredSortedCoinControlUtxos(nowSec) {
    const now = typeof nowSec === 'number' ? nowSec : Math.floor(Date.now() / 1000);
    const q = (state.coinControl.search || '').trim().toLowerCase();
    const sortMode = state.coinControl.sort || 'amount-desc';
    const list = state.utxos.filter((u) => {
      if (!u || !u.txid) return false;
      if (!q) return true;
      const lbl = getAddressLabel(u.address || '');
      return `${u.address || ''} ${lbl} ${u.txid || ''}:${u.vout}`.toLowerCase().includes(q);
    });
    list.sort((a, b) => compareUtxosBySort(a, b, sortMode, now));
    return list;
  }

  function formatUtxoDateShort(u, stakeMat) {
    const ts = getUtxoTimestamp(u);
    if (ts > 0) return fmtTimestamp(ts);
    if (stakeMat && stakeMat.unconfirmed) return 'Pending';
    if (stakeMat && stakeMat.progress > 0) return `~${fmtShortAge(stakeMat.progress)} ago`;
    return '—';
  }

  function renderCoinControlModal() {
    const cc = state.coinControl;
    const nowSec = Math.floor(Date.now() / 1000);
    const sendAmt = $('send-amount') ? Number($('send-amount').value) : 0;
    const plan = computeCoinControlPlan(cc.draftKeys, sendAmt);

    $('cc-stat-count').textContent = fmtInt(plan.utxos.length);
    $('cc-stat-bytes').textContent = plan.utxos.length ? `~${fmtInt(plan.estBytes)} bytes est.` : '0 bytes est.';
    $('cc-stat-amount').textContent = `${fmtAmount(fromSats(plan.totalSats), 8)} XCCX`;
    $('cc-stat-total-avail').textContent = `of ${fmtInt(state.utxos.length)} UTXO${state.utxos.length === 1 ? '' : 's'}`;
    $('cc-stat-fee').textContent = `${fmtAmount(fromSats(plan.feeSats), 8)} XCCX`;
    const baseFeeNum = Number(fromSats(getBaseFeePerKbSats()).toFixed(8));
    $('cc-stat-feerate').textContent = `${baseFeeNum} Minimum transaction fee`;

    const afterEl = $('cc-stat-after');
    const changeSubEl = $('cc-stat-change');
    if (plan.insufficient) {
      afterEl.textContent = `${fmtAmount(fromSats(plan.maxSendSats), 8)} XCCX`;
      afterEl.className = 'mono tabular status-err';
      changeSubEl.textContent = 'Selected < Send amount + fee';
      changeSubEl.className = 'metric-sub mono tabular status-err';
    } else if (plan.sendSats > 0 && plan.utxos.length > 0) {
      afterEl.textContent = `${fmtAmount(fromSats(plan.changeSats), 8)} XCCX`;
      afterEl.className = 'mono tabular status-ok';
      changeSubEl.textContent =
        plan.dustAbsorbedSats > 0
          ? `Dust (+${fmtAmount(fromSats(plan.dustAbsorbedSats), 6)}) added to fee`
          : 'Estimated change returned';
      changeSubEl.className = 'metric-sub mono tabular';
    } else {
      afterEl.textContent = `${fmtAmount(fromSats(plan.maxSendSats), 8)} XCCX`;
      afterEl.className = 'mono tabular';
      changeSubEl.textContent = 'Max sendable after fee';
      changeSubEl.className = 'metric-sub mono tabular';
    }

    const visible = getFilteredSortedCoinControlUtxos(nowSec);
    const tbody = $('cc-utxo-tbody');
    clearNode(tbody);

    const checkAll = $('cc-check-all');
    if (checkAll) {
      const allVisibleSelected =
        visible.length > 0 && visible.every((u) => cc.draftKeys.has(utxoOutpointKey(u)));
      checkAll.checked = allVisibleSelected;
      checkAll.indeterminate =
        !allVisibleSelected && visible.some((u) => cc.draftKeys.has(utxoOutpointKey(u)));
    }

    if (!visible.length) {
      const tr = document.createElement('tr');
      const td = el(
        'td',
        'empty-cell',
        state.utxos.length ? 'No UTXOs match your filter.' : 'No spendable UTXOs found in wallet.'
      );
      td.colSpan = 7;
      tr.appendChild(td);
      tbody.appendChild(tr);
      return;
    }

    const viewMode = cc.viewMode || 'tree';

    if (viewMode === 'tree') {
      const groupMap = new Map();
      visible.forEach((u) => {
        const addr = u.address || '(no address)';
        let grp = groupMap.get(addr);
        if (!grp) {
          grp = {
            address: addr,
            label: getAddressLabel(addr),
            utxos: [],
            totalSats: 0,
            matureCount: 0,
            minProgress: Infinity,
            maxProgress: 0,
            maxConfs: 0,
            minConfs: Infinity,
          };
          groupMap.set(addr, grp);
        }
        const mat = getUtxoStakeMaturity(u, nowSec);
        const confs = Number(u.confirmations || 0);
        grp.utxos.push({ u, mat });
        grp.totalSats += toSats(u.amount);
        if (mat.mature) grp.matureCount += 1;
        if (mat.progress < grp.minProgress) grp.minProgress = mat.progress;
        if (mat.progress > grp.maxProgress) grp.maxProgress = mat.progress;
        if (confs > grp.maxConfs) grp.maxConfs = confs;
        if (confs < grp.minConfs) grp.minConfs = confs;
      });

      const groups = Array.from(groupMap.values());
      const sortMode = cc.sort || 'amount-desc';
      groups.sort((a, b) => {
        if (sortMode === 'amount-asc') return a.totalSats - b.totalSats;
        if (sortMode === 'maturity-desc') return b.maxProgress - a.maxProgress || b.totalSats - a.totalSats;
        if (sortMode === 'maturity-asc') return a.minProgress - b.minProgress || b.totalSats - a.totalSats;
        if (sortMode === 'confs-desc') return b.maxConfs - a.maxConfs || b.totalSats - a.totalSats;
        if (sortMode === 'confs-asc') return a.minConfs - b.minConfs || b.totalSats - a.totalSats;
        return b.totalSats - a.totalSats;
      });

      function createDoubleChevronSvg() {
        const svgNS = 'http://www.w3.org/2000/svg';
        const svg = document.createElementNS(svgNS, 'svg');
        svg.setAttribute('class', 'cc-double-chevron');
        svg.setAttribute('viewBox', '0 0 14 14');
        svg.setAttribute('width', '13');
        svg.setAttribute('height', '13');
        svg.setAttribute('aria-hidden', 'true');
        const p1 = document.createElementNS(svgNS, 'path');
        p1.setAttribute('d', 'M3.2 3L7.2 7L3.2 11');
        const p2 = document.createElementNS(svgNS, 'path');
        p2.setAttribute('d', 'M7.2 3L11.2 7L7.2 11');
        svg.appendChild(p1);
        svg.appendChild(p2);
        return svg;
      }

      groups.forEach((grp) => {
        const isExpanded = cc.expandedAddresses.has(grp.address);
        const selectedCount = grp.utxos.reduce(
          (acc, item) => acc + (cc.draftKeys.has(utxoOutpointKey(item.u)) ? 1 : 0),
          0
        );
        const allSelected = selectedCount === grp.utxos.length && grp.utxos.length > 0;
        const someSelected = selectedCount > 0 && !allSelected;

        const grpTr = el('tr', `cc-row is-group${allSelected || someSelected ? ' is-selected' : ''}`);
        if (grp.address && !grp.address.startsWith('(')) {
          grpTr.dataset.copyAddress = grp.address;
        }

        const ctrlTd = el('td', 'cc-col-tree-check');
        const ctrlWrap = el('span', 'cc-tree-ctrl');

        const expBtn = el('button', `cc-expand-btn${isExpanded ? ' is-expanded' : ''}`);
        expBtn.type = 'button';
        expBtn.setAttribute('aria-expanded', isExpanded ? 'true' : 'false');
        expBtn.setAttribute('aria-label', `${isExpanded ? 'Collapse' : 'Expand'} ${grp.address}`);
        expBtn.appendChild(createDoubleChevronSvg());
        expBtn.addEventListener('click', (e) => {
          e.stopPropagation();
          if (cc.expandedAddresses.has(grp.address)) cc.expandedAddresses.delete(grp.address);
          else cc.expandedAddresses.add(grp.address);
          renderCoinControlModal();
        });
        ctrlWrap.appendChild(expBtn);

        const grpChk = document.createElement('input');
        grpChk.type = 'checkbox';
        grpChk.checked = allSelected;
        grpChk.indeterminate = someSelected;
        grpChk.setAttribute('aria-label', `Select all ${grp.utxos.length} outputs for ${grp.address}`);
        grpChk.addEventListener('click', (e) => e.stopPropagation());
        grpChk.addEventListener('change', () => {
          grp.utxos.forEach(({ u }) => {
            const k = utxoOutpointKey(u);
            if (grpChk.checked) cc.draftKeys.add(k);
            else cc.draftKeys.delete(k);
          });
          renderCoinControlModal();
        });
        ctrlWrap.appendChild(grpChk);
        ctrlWrap.appendChild(el('span', 'cc-group-count mono tabular', `(${grp.utxos.length})`));
        ctrlTd.appendChild(ctrlWrap);
        grpTr.appendChild(ctrlTd);

        grpTr.appendChild(el('td', 'num mono tabular cc-col-amt', fmtAmount(fromSats(grp.totalSats), 8)));

        const lblTd = el('td', 'cc-col-label');
        if (grp.label) {
          lblTd.title = grp.label;
          lblTd.appendChild(el('span', 'addr-label', grp.label));
        } else {
          lblTd.appendChild(el('span', 'cc-no-label', '(no label)'));
        }
        grpTr.appendChild(lblTd);

        const addrTd = el('td', 'cc-col-addr');
        const internal = isInternalAddress(grp.address);
        const addrSpan = el('span', `mono cc-addr-text ${internal ? 'status-ok' : ''}`, grp.address);
        addrSpan.title = `${grp.address} — Right-click to copy`;
        if (grp.address && !grp.address.startsWith('(')) {
          addrSpan.dataset.copyAddress = grp.address;
        }
        addrTd.appendChild(addrSpan);
        grpTr.appendChild(addrTd);

        grpTr.appendChild(el('td', 'meta-text', ''));
        grpTr.appendChild(el('td', 'num meta-text', ''));

        const matTd = document.createElement('td');
        const matWrap = el('span', 'maturity-cell');
        const allMature = grp.matureCount === grp.utxos.length;
        const grpProg = allMature ? STAKE_MIN_AGE_SEC : grp.minProgress === Infinity ? 0 : grp.minProgress;
        const grpTip = allMature
          ? `All ${grp.utxos.length} UTXOs stake-ready`
          : `${grp.matureCount} of ${grp.utxos.length} UTXOs stake-ready (60m min stake age)`;
        matWrap.title = grpTip;
        matWrap.appendChild(createMaturityPinwheel(grpProg, STAKE_MIN_AGE_SEC, grpTip));
        matWrap.appendChild(
          el(
            'span',
            allMature ? 'status-ok' : grp.matureCount > 0 ? 'status-warn' : 'status-caution',
            allMature ? 'Stake-ready' : `${grp.matureCount}/${grp.utxos.length} ready`
          )
        );
        matTd.appendChild(matWrap);
        grpTr.appendChild(matTd);

        grpTr.addEventListener('click', () => {
          if (cc.expandedAddresses.has(grp.address)) cc.expandedAddresses.delete(grp.address);
          else cc.expandedAddresses.add(grp.address);
          renderCoinControlModal();
        });

        tbody.appendChild(grpTr);

        if (isExpanded) {
          grp.utxos.forEach(({ u, mat }) => {
            const key = utxoOutpointKey(u);
            const selected = cc.draftKeys.has(key);
            const confs = Number(u.confirmations || 0);

            const childTr = el('tr', `cc-row is-child${selected ? ' is-selected' : ''}`);
            if (u.address) childTr.dataset.copyAddress = u.address;
            if (u.txid) childTr.dataset.copyTxid = u.txid;

            const cChkTd = el('td', 'cc-col-tree-check');
            const cWrap = el('span', 'cc-tree-ctrl is-child');
            const chk = document.createElement('input');
            chk.type = 'checkbox';
            chk.checked = selected;
            chk.setAttribute('aria-label', `Select UTXO ${shortHash(u.txid, 8, 6)}:${u.vout}`);
            chk.addEventListener('click', (e) => e.stopPropagation());
            chk.addEventListener('change', () => {
              if (chk.checked) cc.draftKeys.add(key);
              else cc.draftKeys.delete(key);
              renderCoinControlModal();
            });
            cWrap.appendChild(chk);
            cChkTd.appendChild(cWrap);
            childTr.appendChild(cChkTd);

            childTr.appendChild(el('td', 'num mono tabular', fmtAmount(Number(u.amount || 0), 8)));
            childTr.appendChild(el('td', '', ''));

            const outTd = el('td', 'mono cc-child-outpoint', `${shortHash(u.txid || '', 12, 8)}:${u.vout}`);
            outTd.title = `${u.txid}:${u.vout} — Right-click to copy address or txid`;
            childTr.appendChild(outTd);

            childTr.appendChild(el('td', 'mono tabular', formatUtxoDateShort(u, mat)));
            childTr.appendChild(el('td', 'num mono tabular', fmtInt(confs)));

            const cMatTd = document.createElement('td');
            const cMatWrap = el('span', 'maturity-cell');
            cMatWrap.title = mat.tooltip;
            cMatWrap.appendChild(createMaturityPinwheel(mat.progress, mat.target, mat.tooltip));
            cMatWrap.appendChild(el('span', mat.statusClass, mat.label));
            cMatTd.appendChild(cMatWrap);
            childTr.appendChild(cMatTd);

            childTr.addEventListener('click', () => {
              if (cc.draftKeys.has(key)) cc.draftKeys.delete(key);
              else cc.draftKeys.add(key);
              renderCoinControlModal();
            });

            tbody.appendChild(childTr);
          });
        }
      });
      return;
    }

    // List mode (flat individual UTXOs)
    visible.slice(0, 400).forEach((u) => {
      const key = utxoOutpointKey(u);
      const selected = cc.draftKeys.has(key);
      const confs = Number(u.confirmations || 0);
      const stakeMat = getUtxoStakeMaturity(u, nowSec);

      const tr = el('tr', `cc-row${selected ? ' is-selected' : ''}`);
      if (u.address) tr.dataset.copyAddress = u.address;
      if (u.txid) tr.dataset.copyTxid = u.txid;

      const chkTd = el('td', 'cc-col-tree-check');
      const chk = document.createElement('input');
      chk.type = 'checkbox';
      chk.checked = selected;
      chk.setAttribute('aria-label', `Select UTXO ${shortHash(u.txid, 8, 6)}:${u.vout}`);
      chk.addEventListener('click', (e) => e.stopPropagation());
      chk.addEventListener('change', () => {
        if (chk.checked) cc.draftKeys.add(key);
        else cc.draftKeys.delete(key);
        renderCoinControlModal();
      });
      chkTd.appendChild(chk);
      tr.appendChild(chkTd);

      tr.appendChild(el('td', 'num mono tabular', fmtAmount(Number(u.amount || 0), 8)));

      const lbl = getAddressLabel(u.address || '');
      const lblTd = document.createElement('td');
      if (lbl) lblTd.appendChild(el('span', 'addr-label', lbl));
      else lblTd.appendChild(el('span', 'cc-no-label', '(no label)'));
      tr.appendChild(lblTd);

      const addrTd = document.createElement('td');
      const addrWrap = el('div', 'addr-cell');
      addrWrap.appendChild(
        el('span', `mono ${isInternalAddress(u.address || '') ? 'status-ok' : ''}`, shortHash(u.address || '', 14, 10))
      );
      addrWrap.appendChild(el('span', 'addr-hash-sub mono', `${shortHash(u.txid || '', 8, 6)}:${u.vout}`));
      addrTd.title = `${u.address || ''} · ${u.txid}:${u.vout} — Right-click to copy`;
      addrTd.appendChild(addrWrap);
      tr.appendChild(addrTd);

      tr.appendChild(el('td', 'mono tabular', formatUtxoDateShort(u, stakeMat)));
      tr.appendChild(el('td', 'num mono tabular', fmtInt(confs)));

      const matTd = document.createElement('td');
      const matWrap = el('span', 'maturity-cell');
      matWrap.title = stakeMat.tooltip;
      matWrap.appendChild(createMaturityPinwheel(stakeMat.progress, stakeMat.target, stakeMat.tooltip));
      matWrap.appendChild(el('span', stakeMat.statusClass, stakeMat.label));
      matTd.appendChild(matWrap);
      tr.appendChild(matTd);

      tr.addEventListener('click', () => {
        if (cc.draftKeys.has(key)) cc.draftKeys.delete(key);
        else cc.draftKeys.add(key);
        renderCoinControlModal();
      });

      tbody.appendChild(tr);
    });
  }

  function openCoinControlModal() {
    const cc = state.coinControl;
    cc.draftKeys = new Set(cc.selectedKeys);
    cc.expandedAddresses.clear();
    if ($('cc-search')) $('cc-search').value = cc.search || '';
    if ($('cc-sort')) $('cc-sort').value = cc.sort || 'amount-desc';
    if ($('cc-mode-tree')) $('cc-mode-tree').checked = (cc.viewMode || 'tree') === 'tree';
    if ($('cc-mode-list')) $('cc-mode-list').checked = cc.viewMode === 'list';
    if ($('cc-change-addr')) $('cc-change-addr').value = cc.changeAddress || '';
    renderCoinControlModal();
    openModal('modal-coin-control');
  }

  function applyCoinControlSelection(useMax) {
    const cc = state.coinControl;
    const changeAddr = $('cc-change-addr') ? $('cc-change-addr').value.trim() : '';
    cc.selectedKeys = new Set(cc.draftKeys);
    cc.changeAddress = changeAddr;
    closeModal('modal-coin-control');

    if (useMax && cc.selectedKeys.size > 0) {
      const plan = computeCoinControlPlan(cc.selectedKeys, 0);
      if (plan.maxSendSats > 0 && $('send-amount')) {
        $('send-amount').value = fromSats(plan.maxSendSats).toFixed(8);
      } else {
        showToast('Selected UTXOs do not exceed the minimum network fee (0.01 XCCX).', 'err');
      }
    }

    renderSendCoinControlSummary();
    if (cc.selectedKeys.size > 0) {
      showToast(
        `Coin Control: ${cc.selectedKeys.size} UTXO${cc.selectedKeys.size === 1 ? '' : 's'} selected.`,
        'ok'
      );
    }
  }

  async function refreshSmsg() {
    if (!state.connected || state.shuttingDown || state.previewMode) return;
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

  function renderBlockIntervalsChart() {
    const card = $('block-intervals-card');
    const plotWrap = $('bi-plot-wrap');
    if (!card || !plotWrap) return;

    const bi = state.blockIntervals;
    if (!state.connected && !bi) {
      card.hidden = true;
      return;
    }
    card.hidden = false;

    const targetSec = bi && typeof bi.targetSec === 'number' && bi.targetSec > 0 ? bi.targetSec : 64;
    const list = bi && Array.isArray(bi.intervals) ? bi.intervals : [];
    const metaEl = $('bi-meta');
    const avgEl = $('bi-avg');
    const minEl = $('bi-min');
    const maxEl = $('bi-max');
    const hoverEl = $('bi-hover');

    if (hoverEl) {
      hoverEl.hidden = true;
      hoverEl.textContent = '';
    }

    if (list.length === 0) {
      if (metaEl) metaEl.textContent = `0 blocks · ${targetSec}s target`;
      if (avgEl) avgEl.textContent = '—';
      if (minEl) minEl.textContent = '—';
      if (maxEl) maxEl.textContent = '—';
      clearNode(plotWrap);
      plotWrap.appendChild(el('div', 'bi-empty mono', 'Awaiting local chain blocks…'));
      return;
    }

    const dts = list.map((item) => Math.max(0, Number(item.dt || 0)));
    const avgSec =
      typeof bi.avgSec === 'number' && Number.isFinite(bi.avgSec)
        ? bi.avgSec
        : dts.reduce((a, b) => a + b, 0) / dts.length;
    const minSec = typeof bi.minSec === 'number' ? bi.minSec : Math.min(...dts);
    const maxSec = typeof bi.maxSec === 'number' ? bi.maxSec : Math.max(...dts);

    if (metaEl) metaEl.textContent = `${list.length} block${list.length === 1 ? '' : 's'} · ${targetSec}s target`;
    if (avgEl) avgEl.textContent = `${avgSec.toFixed(1)}s`;
    if (minEl) minEl.textContent = `${Math.round(minSec)}s`;
    if (maxEl) maxEl.textContent = `${Math.round(maxSec)}s`;

    const svgNS = 'http://www.w3.org/2000/svg';
    const vbW = 1000;
    const vbH = 30;
    const yMax = Math.max(targetSec * 2, Math.min(480, Math.ceil(maxSec * 1.12)));

    const svg = document.createElementNS(svgNS, 'svg');
    svg.setAttribute('class', 'bi-svg');
    svg.setAttribute('viewBox', `0 0 ${vbW} ${vbH}`);
    svg.setAttribute('preserveAspectRatio', 'none');

    // Dashed 64s target reference line
    const targetY = Math.max(1.5, Math.min(vbH - 1.5, vbH - (targetSec / yMax) * (vbH - 2)));
    const line = document.createElementNS(svgNS, 'line');
    line.setAttribute('class', 'bi-target-line');
    line.setAttribute('x1', '0');
    line.setAttribute('x2', String(vbW));
    line.setAttribute('y1', targetY.toFixed(2));
    line.setAttribute('y2', targetY.toFixed(2));
    svg.appendChild(line);

    const n = list.length;
    const slotW = vbW / n;
    const gap = Math.min(4, slotW * 0.24);
    const barW = Math.max(2, slotW - gap);

    for (let i = 0; i < n; i += 1) {
      const item = list[i];
      const dt = dts[i];
      const clampedDt = Math.min(dt, yMax);
      const barH = Math.max(2.5, (clampedDt / yMax) * (vbH - 2));
      const x = i * slotW + gap * 0.5;
      const y = vbH - barH;

      const rect = document.createElementNS(svgNS, 'rect');
      rect.setAttribute('class', dt > 120 ? 'bi-bar is-slow' : 'bi-bar');
      rect.setAttribute('x', x.toFixed(2));
      rect.setAttribute('y', y.toFixed(2));
      rect.setAttribute('width', barW.toFixed(2));
      rect.setAttribute('height', barH.toFixed(2));
      rect.setAttribute('rx', '1');

      const kind = item.pos ? 'PoS' : 'PoW';
      const timeLabel = item.t ? new Date(Number(item.t) * 1000).toLocaleTimeString() : '';
      const tipText = `Block #${fmtInt(item.h)} · ${Math.round(dt)}s · ${kind}${timeLabel ? ` · ${timeLabel}` : ''}`;

      const title = document.createElementNS(svgNS, 'title');
      title.textContent = tipText;
      rect.appendChild(title);

      rect.addEventListener('mouseenter', () => {
        if (hoverEl) {
          hoverEl.textContent = tipText;
          hoverEl.hidden = false;
        }
      });
      rect.addEventListener('mouseleave', () => {
        if (hoverEl) {
          hoverEl.hidden = true;
        }
      });

      svg.appendChild(rect);
    }

    clearNode(plotWrap);
    plotWrap.appendChild(svg);
  }

  /* ---- Renderers ---- */
  function renderAll() {
    const info = state.info || {};
    const stk = state.staking || {};

    const avail = Number(info.balance || 0);
    const stakingAmt = Number(info.stake || 0);
    const immature = Number(info.newmint || 0);
    const total = avail + stakingAmt + immature;

    $('sidebar-conn-state').textContent = state.previewMode
      ? 'Preview USB'
      : state.meta.portable
        ? 'Portable USB'
        : 'Connected';
    $('sidebar-height').textContent = fmtInt(info.blocks);
    $('sidebar-peers').textContent = fmtInt(info.connections);

    renderBlockIntervalsChart();
    renderSyncBanner();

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
    const isUnencrypted = state.connected && !hasLockField && !state.walletEncryptedPendingRestart;

    const lockBtn = $('btn-wallet-lock');
    const encryptBtn = $('btn-wallet-encrypt');
    const unencBanner = $('unencrypted-banner');
    const ovStakeBtn = $('ov-btn-stake-unlock');
    const stkStakeBtn = $('stk-btn-stake-unlock');

    if (hasLockField) {
      lockBtn.hidden = false;
      lockBtn.textContent = isLocked ? 'Unlock Wallet' : 'Lock Wallet';
      lockBtn.dataset.mode = isLocked ? 'unlock' : 'lock';
      if (encryptBtn) encryptBtn.hidden = true;
      if (unencBanner) unencBanner.hidden = true;
      if (ovStakeBtn) ovStakeBtn.hidden = !isLocked;
      if (stkStakeBtn) stkStakeBtn.hidden = !isLocked;
      $('ov-lock-state').textContent = isLocked ? 'Wallet encrypted (locked)' : 'Wallet encrypted (unlocked)';
      $('ov-lock-state').className = 'metric-sub';
    } else if (isUnencrypted) {
      lockBtn.hidden = true;
      if (encryptBtn) encryptBtn.hidden = false;
      if (unencBanner) unencBanner.hidden = false;
      if (ovStakeBtn) ovStakeBtn.hidden = true;
      if (stkStakeBtn) stkStakeBtn.hidden = true;
      $('ov-lock-state').textContent = 'Unencrypted wallet.dat (Action Required)';
      $('ov-lock-state').className = 'metric-sub status-caution';

      if (!state.encryptionPromptDismissed && !state.previewMode) {
        const encModal = $('modal-encrypt-wallet');
        if (encModal && encModal.hidden) {
          openEncryptModal();
        }
      }
    } else {
      lockBtn.hidden = true;
      if (encryptBtn) encryptBtn.hidden = true;
      if (unencBanner) unencBanner.hidden = true;
      if (ovStakeBtn) ovStakeBtn.hidden = true;
      if (stkStakeBtn) stkStakeBtn.hidden = true;
      $('ov-lock-state').textContent = state.walletEncryptedPendingRestart
        ? 'Encrypted — restart PhoeniX'
        : 'Encryption —';
      $('ov-lock-state').className = `metric-sub ${state.walletEncryptedPendingRestart ? 'status-ok' : ''}`;
    }

    // Send view hints & Coin Control summary
    $('send-available-hint').textContent = `Available: ${fmtAmount(avail, 8)} XCCX`;
    $('send-fee-rate').textContent = fmtAmount(Math.max(0.01, Number(info.paytxfee || 0)), 6);
    renderSendCoinControlSummary();
    const ccModal = $('modal-coin-control');
    if (ccModal && !ccModal.hidden) {
      renderCoinControlModal();
    }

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

  function createMaturityPinwheel(confs, target, tooltipText) {
    const svgNS = 'http://www.w3.org/2000/svg';
    const safeTarget = Math.max(1, Number(target || 3));
    const safeConfs = Math.max(0, Number(confs || 0));
    const ratio = Math.min(1, safeConfs / safeTarget);
    const isMature = ratio >= 1;
    const litBlades = isMature
      ? 6
      : safeConfs <= 0
        ? 0
        : Math.min(5, Math.max(1, Math.round(ratio * 6)));

    const svg = document.createElementNS(svgNS, 'svg');
    svg.setAttribute(
      'class',
      `maturity-pinwheel${isMature ? ' is-mature' : safeConfs > 0 ? ' is-maturing' : ' is-unconfirmed'}`
    );
    svg.setAttribute('viewBox', '0 0 18 18');
    svg.setAttribute('width', '16');
    svg.setAttribute('height', '16');
    svg.setAttribute('aria-label', tooltipText || `${safeConfs}/${safeTarget} confirmations`);

    const titleEl = document.createElementNS(svgNS, 'title');
    titleEl.textContent = tooltipText || `${safeConfs}/${safeTarget} confirmations`;
    svg.appendChild(titleEl);

    const cx = 9;
    const cy = 9;
    const R = 7.4;
    const rCtrl = 4.35;
    const bend = 0.36;

    for (let i = 0; i < 6; i += 1) {
      const a0 = -Math.PI / 2 + i * (Math.PI / 3);
      const a1 = a0 + Math.PI / 3;
      const x0 = cx + R * Math.cos(a0);
      const y0 = cy + R * Math.sin(a0);
      const x1 = cx + R * Math.cos(a1);
      const y1 = cy + R * Math.sin(a1);
      const c0x = cx + rCtrl * Math.cos(a0 + bend);
      const c0y = cy + rCtrl * Math.sin(a0 + bend);
      const c1x = cx + rCtrl * Math.cos(a1 + bend);
      const c1y = cy + rCtrl * Math.sin(a1 + bend);

      const d =
        `M ${cx} ${cy} ` +
        `Q ${c0x.toFixed(2)} ${c0y.toFixed(2)} ${x0.toFixed(2)} ${y0.toFixed(2)} ` +
        `A ${R} ${R} 0 0 1 ${x1.toFixed(2)} ${y1.toFixed(2)} ` +
        `Q ${c1x.toFixed(2)} ${c1y.toFixed(2)} ${cx} ${cy} Z`;

      const blade = document.createElementNS(svgNS, 'path');
      blade.setAttribute('d', d);
      blade.setAttribute('class', i < litBlades ? 'pw-blade is-lit' : 'pw-blade');
      svg.appendChild(blade);
    }

    const hub = document.createElementNS(svgNS, 'circle');
    hub.setAttribute('cx', String(cx));
    hub.setAttribute('cy', String(cy));
    hub.setAttribute('r', '2.05');
    hub.setAttribute(
      'class',
      isMature ? 'pw-hub is-mature' : safeConfs > 0 ? 'pw-hub is-maturing' : 'pw-hub'
    );
    svg.appendChild(hub);

    return svg;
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
      const confs = Math.max(0, Number(tx.confirmations || 0));
      const isCoinbaseOrStake =
        tx.category === 'generate' || tx.category === 'immature' || Boolean(tx.generated);
      // XCCX consensus: nCoinbaseMaturity = 100 blocks; Qt RecommendedNumConfirmations = 3 blocks
      const targetConfs = isCoinbaseOrStake ? 100 : 3;
      const tipText =
        confs >= targetConfs
          ? `${isCoinbaseOrStake ? 'Mature' : 'Confirmed'} (${fmtInt(confs)} confirmations)`
          : confs === 0
            ? `Unconfirmed (0 / ${targetConfs} confirmations)`
            : `${isCoinbaseOrStake ? 'Maturing' : 'Confirming'} (${fmtInt(confs)} / ${targetConfs} confirmations)`;

      const typeTd = document.createElement('td');
      const typeWrap = el('span', 'maturity-cell');
      typeWrap.appendChild(createMaturityPinwheel(confs, targetConfs, tipText));
      typeWrap.appendChild(el('span', '', cat));
      typeTd.appendChild(typeWrap);
      tr.appendChild(typeTd);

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
    const qrAddrEl = $('qr-address-text');
    qrAddrEl.textContent = lbl ? `${lbl} · ${address}` : address;
    qrAddrEl.dataset.copyAddress = address;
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

    const nowSec = Math.floor(Date.now() / 1000);
    const q = state.utxoSearch.trim().toLowerCase();
    const list = state.utxos.filter((u) => {
      if (!q) return true;
      const lbl = getAddressLabel(u.address || '');
      return `${u.address || ''} ${lbl} ${u.txid || ''}`.toLowerCase().includes(q);
    });
    list.sort((a, b) => compareUtxosBySort(a, b, state.utxoSort || 'maturity-desc', nowSec));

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
      if (u.address) tr.dataset.copyAddress = u.address;
      if (u.txid) tr.dataset.copyTxid = u.txid;
      const confs = Number(u.confirmations || 0);
      const stakeMat = getUtxoStakeMaturity(u, nowSec);
      const addrTd = document.createElement('td');
      addrTd.appendChild(renderAddressButton(u.address || '', false));
      tr.appendChild(addrTd);
      tr.appendChild(el('td', 'mono', `${shortHash(u.txid || '', 10, 6)}:${u.vout}`));
      tr.appendChild(el('td', 'num mono tabular', fmtInt(confs)));
      const matTd = document.createElement('td');
      const matWrap = el('span', 'maturity-cell');
      matWrap.title = stakeMat.tooltip;
      matWrap.appendChild(createMaturityPinwheel(stakeMat.progress, stakeMat.target, stakeMat.tooltip));
      matWrap.appendChild(el('span', stakeMat.statusClass, stakeMat.label));
      matTd.appendChild(matWrap);
      tr.appendChild(matTd);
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
    if (state.meta.portable) modeParts.push('Portable USB ./xccx-phoenix');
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

    const lastEl = $('nd-bootstrap-last-status');
    if (lastEl) {
      const bs = state.meta && state.meta.bootstrapStatus;
      if (bs && bs.message) {
        lastEl.hidden = false;
        const prefix = bs.phase === 'error' ? 'Last bootstrap notice: ' : 'Last bootstrap status: ';
        lastEl.textContent = prefix + bs.message;
        lastEl.className = bs.phase === 'error' ? 'field-hint status-caution' : 'field-hint status-ok';
      } else {
        lastEl.hidden = true;
      }
    }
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
    $('ov-btn-stake-unlock').addEventListener('click', () => openStakingUnlockModal());
    $('stk-btn-stake-unlock').addEventListener('click', () => openStakingUnlockModal());

    // Interactive Preview Scenario Switcher (only visible when ?preview=1)
    document.querySelectorAll('#preview-scenario-group .seg-btn').forEach((btn) => {
      btn.addEventListener('click', () => {
        if (!state.previewMode) return;
        const sc = btn.dataset.previewScenario || 'syncing';
        applyPreviewScenario(sc, sc === 'unencrypted');
      });
    });

    // Modal closers
    document.querySelectorAll('[data-close-modal]').forEach((btn) => {
      btn.addEventListener('click', () => {
        if (btn.dataset.closeModal === 'modal-unlock' && $('unlock-passphrase')) {
          $('unlock-passphrase').value = '';
        }
        closeModal(btn.dataset.closeModal);
      });
    });

    // First-Run Wallet Encryption Flow
    $('btn-wallet-encrypt').addEventListener('click', () => openEncryptModal());
    $('btn-open-encrypt-banner').addEventListener('click', () => openEncryptModal());
    $('btn-encrypt-later').addEventListener('click', () => closeEncryptModal(true));
    $('btn-encrypt-close-x').addEventListener('click', () => closeEncryptModal(true));
    $('btn-encrypt-done').addEventListener('click', () => closeEncryptModal(true));

    $('btn-toggle-encrypt-vis').addEventListener('click', () => {
      const p1 = $('encrypt-passphrase');
      const p2 = $('encrypt-passphrase-confirm');
      const show = isSecretMasked(p1);
      setSecretMasked(p1, !show);
      setSecretMasked(p2, !show);
      $('btn-toggle-encrypt-vis').textContent = show ? 'Hide' : 'Show';
    });

    $('encrypt-passphrase').addEventListener('input', updateEncryptFormState);
    $('encrypt-passphrase-confirm').addEventListener('input', updateEncryptFormState);
    $('encrypt-ack').addEventListener('change', updateEncryptFormState);

    const submitEncryptWallet = async () => {
      const pass1 = $('encrypt-passphrase').value;
      const pass2 = $('encrypt-passphrase-confirm').value;
      const ack = $('encrypt-ack').checked;
      if (pass1.length < 8 || pass1.length > 256) {
        showToast('Passphrase must be between 8 and 256 characters.', 'err');
        return;
      }
      if (pass1 !== pass2) {
        showToast('Passphrases do not match.', 'err');
        return;
      }
      if (!ack) {
        showToast('Confirm the passphrase backup acknowledgment to continue.', 'err');
        return;
      }

      const submitBtn = $('btn-encrypt-submit');
      submitBtn.disabled = true;
      submitBtn.textContent = 'Encrypting wallet.dat…';

      try {
        let message;
        if (state.previewMode) {
          message =
            'Preview simulated: wallet encrypted; BlockChainCoinX server stopping safely. Re-open PhoeniX to unlock your newly encrypted wallet.';
        } else {
          const res = await apiPost('/api/wallet/encrypt', {
            passphrase: pass1,
            confirm: true,
          });
          message =
            (res && res.message) ||
            'Wallet encrypted. Daemon is flushing wallet.dat and stopping safely — reopen PhoeniX to unlock.';
        }

        clearEncryptInputs();
        state.walletEncryptedPendingRestart = true;
        if (state.pollTimer) {
          window.clearInterval(state.pollTimer);
          state.pollTimer = null;
        }
        if (state.previewMode) {
          if (state.info) {
            state.info.unlocked_until = 0;
          }
        } else {
          // encryptwallet stops blockchaincoinxd cleanly; mark disconnected & omit unlocked_until
          // so stale Unlock / Unlock for Staking buttons cannot fire against a stopped daemon.
          state.connected = false;
          if (state.info) {
            delete state.info.unlocked_until;
          }
          $('connection-banner').hidden = false;
          $('connection-banner-title').textContent = 'wallet.dat Encrypted — Restart Required';
          $('connection-banner-text').textContent =
            'blockchaincoinx has flushed your encrypted wallet.dat and stopped cleanly. Close this window and reopen PhoeniX to unlock your wallet.';
          $('btn-retry-conn').hidden = true;
        }

        $('encrypt-form-step').hidden = true;
        $('encrypt-success-step').hidden = false;
        $('encrypt-success-msg').textContent = message;
        $('sidebar-conn-state').textContent = 'Encrypted (Restart)';
        renderAll();
        showToast('wallet.dat encrypted — daemon stopping cleanly.', 'ok');
        if (!state.previewMode) {
          monitorDaemonShutdownForSafeEject(true);
        }
      } catch (err) {
        clearEncryptInputs();
        showToast(err instanceof Error ? err.message : 'Wallet encryption failed.', 'err');
      } finally {
        submitBtn.textContent = 'Encrypt wallet.dat & Stop Daemon';
        updateEncryptFormState();
      }
    };

    $('btn-encrypt-submit').addEventListener('click', submitEncryptWallet);
    ['encrypt-passphrase', 'encrypt-passphrase-confirm'].forEach((id) => {
      const el = $(id);
      if (el) {
        el.addEventListener('keydown', (e) => {
          if (e.key === 'Enter' && !$('btn-encrypt-submit').disabled) {
            e.preventDefault();
            submitEncryptWallet();
          }
        });
      }
    });

    // Safe USB Shutdown
    let shutdownProbeTimer = null;

    function markSafeToEject(isEncryptRestart) {
      const shutBtn = $('btn-safe-shutdown');
      if (shutBtn) {
        shutBtn.disabled = true;
        shutBtn.classList.remove('btn-secondary');
        shutBtn.classList.add('btn-safe-eject');
        shutBtn.textContent = 'Safe to Eject';
        shutBtn.title = 'Daemon has flushed wallet.dat and shut down cleanly. Safe to eject USB drive.';
      }
      if (!isEncryptRestart) {
        $('sidebar-conn-state').textContent = 'Safe to Eject';
        $('connection-banner').hidden = false;
        $('connection-banner-title').textContent = 'Daemon Stopped — Safe to Eject';
        $('connection-banner-text').textContent =
          'BlockChainCoinX has flushed wallet.dat and shut down cleanly. You can safely close this window or eject your USB drive.';
        $('btn-retry-conn').hidden = true;
        showToast('Daemon stopped cleanly — Safe to Eject USB.', 'ok');
      }
    }

    function monitorDaemonShutdownForSafeEject(isEncryptRestart) {
      if (shutdownProbeTimer) {
        window.clearTimeout(shutdownProbeTimer);
        shutdownProbeTimer = null;
      }

      const shutBtn = $('btn-safe-shutdown');
      if (shutBtn) {
        shutBtn.disabled = true;
        shutBtn.classList.remove('btn-safe-eject');
        shutBtn.textContent = 'Shutting Down…';
      }

      // Wait for the embedded HTTP server to go offline, then allow a 6s grace
      // window so bitdb.Flush(true) + StopNode() + USB write cache finish cleanly.
      const FLUSH_GRACE_MS = 6000;
      const MAX_WAIT_MS = 30000;
      const startedAt = Date.now();
      let offlineAt = null;

      async function probeOnce() {
        const now = Date.now();
        if (offlineAt === null) {
          let stillAlive = false;
          try {
            const ctrl = typeof AbortController !== 'undefined' ? new AbortController() : null;
            const abortId = ctrl ? window.setTimeout(() => ctrl.abort(), 1200) : null;
            const res = await fetch('/', {
              method: 'GET',
              cache: 'no-store',
              signal: ctrl ? ctrl.signal : undefined,
            });
            if (abortId) window.clearTimeout(abortId);
            if (res && res.ok) {
              stillAlive = true;
            }
          } catch {
            stillAlive = false;
          }

          if (!stillAlive) {
            offlineAt = Date.now();
          } else if (now - startedAt >= MAX_WAIT_MS) {
            // Timed out waiting for listener to drop; do not falsely claim Safe to Eject
            if (shutBtn) {
              shutBtn.textContent = 'Still Stopping…';
            }
            return;
          }
        }

        if (offlineAt !== null) {
          const elapsedFlush = Date.now() - offlineAt;
          if (elapsedFlush >= FLUSH_GRACE_MS) {
            markSafeToEject(isEncryptRestart);
            return;
          }
          if (shutBtn) {
            const remainSec = Math.max(1, Math.ceil((FLUSH_GRACE_MS - elapsedFlush) / 1000));
            shutBtn.textContent = `Flushing… ${remainSec}s`;
          }
        }

        shutdownProbeTimer = window.setTimeout(probeOnce, 500);
      }

      shutdownProbeTimer = window.setTimeout(probeOnce, 600);
    }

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
        $('sidebar-conn-state').textContent = 'Stopping…';
        $('connection-banner').hidden = false;
        $('connection-banner-title').textContent = 'Node Shutting Down Safely';
        $('connection-banner-text').textContent =
          'Graceful shutdown requested. Waiting for blockchaincoinx to finish flushing wallet.dat and exit before ejecting USB…';
        $('btn-retry-conn').hidden = true;
        showToast('Safe shutdown initiated. Waiting for clean disk flush…', 'ok');
        monitorDaemonShutdownForSafeEject(false);
      } catch (err) {
        showToast(err instanceof Error ? err.message : 'Shutdown request failed.', 'err');
      }
    });

    // Bootstrap Resync (Node tab)
    let resyncPollTimer = null;

    function getSelectedResyncSource() {
      const checked = document.querySelector('input[name="resync-source"]:checked');
      return checked ? checked.value : 'core';
    }

    function normalizeLocalPathInput(raw) {
      let val = String(raw || '').trim();
      if (val.length >= 2 && val.startsWith('"') && val.endsWith('"')) {
        val = val.slice(1, -1).trim();
      }
      return val;
    }

    function updateResyncFormState() {
      const src = getSelectedResyncSource();
      const localWrap = $('resync-local-file-wrap');
      if (localWrap) localWrap.hidden = src !== 'local';

      const ack = $('resync-ack') ? $('resync-ack').checked : false;
      let inputValid = true;
      if (src === 'local') {
        const fp = normalizeLocalPathInput($('resync-local-path') ? $('resync-local-path').value : '');
        const sha = ($('resync-local-sha') ? $('resync-local-sha').value : '').trim();
        const pathOk = fp.length > 7 && /\.tar\.gz$/i.test(fp);
        const shaOk = sha === '' || /^[a-fA-F0-9]{64}(\s+.*)?$/.test(sha);
        inputValid = pathOk && shaOk;
      }
      if ($('btn-resync-submit')) {
        $('btn-resync-submit').disabled = !(ack && inputValid);
      }
    }

    function setResyncProgressUI(phase, pct, msg, etaText, isDone, isError) {
      const phaseLabels = {
        stopping: 'Stopping Daemon Cleanly…',
        downloading: 'Downloading Core Full Bootstrap…',
        verifying: 'Verifying Archive Integrity…',
        extracting: 'Replacing Old Blocks & Extracting…',
        ready: 'Bootstrap Resync Complete',
        error: 'Bootstrap Resync Aborted Safely',
      };
      $('resync-progress-phase').textContent = phaseLabels[phase] || 'Bootstrap Resync Active…';
      $('resync-progress-msg').textContent = msg || 'Working…';
      const clamped = typeof pct === 'number' && Number.isFinite(pct) ? Math.max(0, Math.min(100, pct)) : null;
      $('resync-progress-pct').textContent = clamped !== null ? `${Math.round(clamped)}%` : '…';
      $('resync-progress-eta').textContent = etaText || (isDone ? 'Done' : 'In progress');
      const track = $('resync-progress-track');
      const fill = $('resync-progress-fill');
      if (track && fill) {
        if (clamped === null) {
          fill.classList.add('is-indeterminate');
          fill.classList.remove('is-done');
          fill.style.width = '';
        } else {
          fill.classList.remove('is-indeterminate');
          fill.classList.toggle('is-done', !!isDone && !isError);
          fill.style.width = `${clamped.toFixed(1)}%`;
          track.setAttribute('aria-valuenow', clamped.toFixed(0));
        }
      }
      if ($('resync-done-actions')) {
        $('resync-done-actions').hidden = !isDone;
      }
      if ($('btn-resync-close-x')) {
        $('btn-resync-close-x').hidden = !isDone;
      }
      if ($('resync-progress-foot')) {
        $('resync-progress-foot').textContent = isError
          ? 'Your existing block data and wallet.dat were preserved untouched. PhoeniX is restarting automatically.'
          : isDone
            ? 'PhoeniX is launching a fresh wallet window with the updated blockchain data. You may close this window.'
            : 'Do not close or unplug your USB drive while bootstrap resync is active. PhoeniX will open a fresh wallet window automatically once the daemon restarts.';
      }
    }

    function openBootstrapResyncModal() {
      if (resyncPollTimer) {
        window.clearInterval(resyncPollTimer);
        resyncPollTimer = null;
      }
      const coreRadio = document.querySelector('input[name="resync-source"][value="core"]');
      if (coreRadio) coreRadio.checked = true;
      if ($('resync-local-path')) $('resync-local-path').value = '';
      if ($('resync-local-sha')) $('resync-local-sha').value = '';
      if ($('resync-local-info')) {
        const infoEl = $('resync-local-info');
        infoEl.classList.remove('is-ok');
        clearNode(infoEl);
        infoEl.appendChild(document.createTextNode('Click Browse… to pick your downloaded '));
        infoEl.appendChild(el('code', '', '.tar.gz'));
        infoEl.appendChild(document.createTextNode(' archive (never deleted after extraction).'));
      }
      if ($('resync-ack')) $('resync-ack').checked = false;
      $('resync-config-step').hidden = false;
      $('resync-progress-step').hidden = true;
      if ($('btn-resync-close-x')) $('btn-resync-close-x').hidden = false;
      updateResyncFormState();
      openModal('modal-bootstrap-resync');
    }

    if ($('btn-open-bootstrap-resync')) {
      $('btn-open-bootstrap-resync').addEventListener('click', openBootstrapResyncModal);
    }
    document.querySelectorAll('input[name="resync-source"]').forEach((r) => {
      r.addEventListener('change', updateResyncFormState);
    });
    if ($('resync-local-path')) {
      $('resync-local-path').addEventListener('input', updateResyncFormState);
    }
    if ($('resync-local-sha')) {
      $('resync-local-sha').addEventListener('input', updateResyncFormState);
    }
    if ($('resync-ack')) {
      $('resync-ack').addEventListener('change', updateResyncFormState);
    }
    if ($('btn-resync-browse')) {
      $('btn-resync-browse').addEventListener('click', async () => {
        const btn = $('btn-resync-browse');
        const infoEl = $('resync-local-info');
        if (state.previewMode) {
          $('resync-local-path').value = 'C:\\Users\\6\\Downloads\\xccx-core-latest.tar.gz';
          if (infoEl) {
            infoEl.classList.add('is-ok');
            infoEl.textContent = 'Selected archive (1.54 GB) · Sibling xccx-core-latest.sha256 detected.';
          }
          updateResyncFormState();
          return;
        }
        btn.disabled = true;
        btn.textContent = 'Opening…';
        try {
          const res = await apiPost('/api/node/pick-bootstrap-file', {});
          if (res && !res.cancelled && res.path) {
            $('resync-local-path').value = res.path;
            if (infoEl) {
              const sizeStr =
                typeof res.sizeBytes === 'number' && res.sizeBytes > 0
                  ? res.sizeBytes >= 1024 * 1024 * 1024
                    ? `${(res.sizeBytes / (1024 * 1024 * 1024)).toFixed(2)} GB`
                    : `${(res.sizeBytes / (1024 * 1024)).toFixed(1)} MB`
                  : '';
              const shaNote = res.hasSha256
                ? `Sibling ${res.sha256File || '.sha256'} found (${res.sha256Preview || ''}…) — will auto-verify.`
                : 'No sibling .sha256 found — archive contents will still be verified before replacing blocks.';
              infoEl.classList.toggle('is-ok', !!res.hasSha256);
              infoEl.textContent = sizeStr ? `Selected (${sizeStr}) · ${shaNote}` : shaNote;
            }
            updateResyncFormState();
          }
        } catch (err) {
          showToast(err instanceof Error ? err.message : 'Could not open file picker.', 'err');
        } finally {
          btn.disabled = false;
          btn.textContent = 'Browse…';
        }
      });
    }
    if ($('btn-resync-done')) {
      $('btn-resync-done').addEventListener('click', () => {
        if (resyncPollTimer) {
          window.clearInterval(resyncPollTimer);
          resyncPollTimer = null;
        }
        closeModal('modal-bootstrap-resync');
      });
    }

    if ($('btn-resync-submit')) {
      $('btn-resync-submit').addEventListener('click', async () => {
        const src = getSelectedResyncSource();
        const mode = src === 'p2p' ? 'p2p' : src === 'local' ? 'local' : 'bootstrap';
        const filePath = mode === 'local' ? normalizeLocalPathInput($('resync-local-path').value) : '';
        const sha256 = mode === 'local' && $('resync-local-sha') ? $('resync-local-sha').value.trim() : '';

        $('resync-config-step').hidden = true;
        $('resync-progress-step').hidden = false;
        setResyncProgressUI(
          'stopping',
          2,
          'Cleanly flushing wallet.dat and stopping XCCX daemon before replacing block data…',
          'Stopping…',
          false,
          false
        );

        if (state.previewMode) {
          const steps =
            mode === 'p2p'
              ? [
                  ['extracting', 45, 'Preview: removing old blk*.dat & txleveldb/ (wallet.dat preserved)…', 'Cleaning…', false, false],
                  ['ready', 100, 'Preview: old block data cleared! Restarting PhoeniX for fresh P2P sync.', 'Complete', true, false],
                ]
              : mode === 'local'
                ? [
                    ['verifying', 48, 'Preview: verifying local GitHub Releases archive SHA-256 & tar allowlist…', 'Checking…', false, false],
                    ['extracting', 88, 'Preview: deleting old blk*.dat & txleveldb/ and extracting local archive…', 'Extracting…', false, false],
                    ['ready', 100, 'Preview: local bootstrap resync complete! Restarting PhoeniX wallet.', 'Complete', true, false],
                  ]
                : [
                    ['downloading', 38, 'Preview: downloading verified Core Full Bootstrap archive (610 MB / 1.54 GB)…', 'ETA ~24s', false, false],
                    ['verifying', 82, 'Preview: verifying SHA-256 checksum before touching old blocks…', 'Checking…', false, false],
                    ['extracting', 94, 'Preview: deleting old blk*.dat & txleveldb/ and extracting verified blocks…', 'Extracting…', false, false],
                    ['ready', 100, 'Preview: bootstrap resync complete! Restarting PhoeniX wallet.', 'Complete', true, false],
                  ];
          let idx = 0;
          resyncPollTimer = window.setInterval(() => {
            const st = steps[idx++];
            if (!st) {
              window.clearInterval(resyncPollTimer);
              resyncPollTimer = null;
              return;
            }
            setResyncProgressUI(st[0], st[1], st[2], st[3], st[4], st[5]);
          }, 1100);
          return;
        }

        try {
          const payload =
            mode === 'local'
              ? { confirm: true, mode, filePath, sha256 }
              : { confirm: true, mode };
          await apiPost('/api/node/bootstrap-resync', payload);
          state.shuttingDown = true;
          if (state.pollTimer) {
            window.clearInterval(state.pollTimer);
            state.pollTimer = null;
          }
          $('sidebar-conn-state').textContent = 'Resyncing';

          let missedPolls = 0;
          resyncPollTimer = window.setInterval(async () => {
            try {
              const resp = await fetch('/api/resync-status', {
                method: 'GET',
                cache: 'no-store',
                credentials: 'same-origin',
              });
              if (!resp.ok) throw new Error('status');
              const data = await resp.json();
              missedPolls = 0;
              const bs = data && data.bootstrapStatus;
              if (!bs) return;
              const etaStr =
                typeof bs.etaSec === 'number' && bs.etaSec > 0 ? `ETA ${fmtDuration(bs.etaSec)}` : bs.phase === 'ready' ? 'Restarting…' : 'Active';
              if (bs.phase === 'ready') {
                setResyncProgressUI('ready', 100, bs.message || 'Bootstrap resync complete! Switching to fresh wallet window…', 'Complete', true, false);
                window.clearInterval(resyncPollTimer);
                resyncPollTimer = null;
                window.setTimeout(() => {
                  try {
                    window.close();
                  } catch (_e) {}
                }, 1200);
              } else if (bs.phase === 'error') {
                setResyncProgressUI('error', 100, bs.message || 'Bootstrap failed; old blocks preserved.', 'Restarting…', true, true);
                window.clearInterval(resyncPollTimer);
                resyncPollTimer = null;
              } else {
                setResyncProgressUI(bs.phase || 'downloading', bs.percent, bs.message, etaStr, false, false);
              }
            } catch (_err) {
              missedPolls += 1;
              if (missedPolls >= 3 && missedPolls <= 20) {
                setResyncProgressUI(
                  'stopping',
                  null,
                  'Waiting for daemon shutdown & bootstrap worker handoff (do not unplug USB)…',
                  'Handoff…',
                  false,
                  false
                );
              }
            }
          }, 1200);
        } catch (err) {
          $('resync-config-step').hidden = false;
          $('resync-progress-step').hidden = true;
          if ($('btn-resync-close-x')) $('btn-resync-close-x').hidden = false;
          showToast(err instanceof Error ? err.message : 'Failed to start bootstrap resync.', 'err');
        }
      });
    }

    // RPC Debug Console tab
    const consoleHistory = [];
    let consoleHistIdx = -1;

    function formatConsoleTime() {
      const d = new Date();
      return d.toTimeString().slice(0, 8);
    }

    function appendConsoleEntry(cmdDisplay, outputText, kind) {
      const out = $('console-output');
      if (!out) return;
      const entry = el('div', 'console-entry');
      if (cmdDisplay) {
        const cmdLine = el('div', 'console-cmd-line');
        cmdLine.appendChild(el('span', 'console-time tabular', formatConsoleTime()));
        cmdLine.appendChild(el('span', '', '>'));
        cmdLine.appendChild(el('span', 'console-cmd-text', cmdDisplay));
        entry.appendChild(cmdLine);
      }
      const pre = el('pre', `console-result${kind ? ` is-${kind}` : ''}`, outputText);
      entry.appendChild(pre);
      out.appendChild(entry);
      out.scrollTop = out.scrollHeight;
    }

    function resetConsoleWelcome() {
      const out = $('console-output');
      if (!out) return;
      clearNode(out);
      appendConsoleEntry(
        '',
        'Welcome to the XCCX PhoeniX RPC Console.\nType "help" for available commands, "clear" to clear output, or use Up/Down arrows for history.\nNote: dumpprivkey / importprivkey / dumpwallet / importwallet / backupwallet are enabled — unlock your wallet first if encrypted, and click Clear after exporting keys.',
        'info'
      );
    }

    function parseConsoleCommandLine(raw) {
      const tokens = [];
      let cur = '';
      let quote = null;
      let wasQuoted = false;
      let escaped = false;
      for (let i = 0; i < raw.length; i += 1) {
        const ch = raw[i];
        if (escaped) {
          cur += ch;
          escaped = false;
          continue;
        }
        if (quote) {
          if (ch === '\\' && quote === '"') {
            escaped = true;
          } else if (ch === quote) {
            quote = null;
          } else {
            cur += ch;
          }
          continue;
        }
        if (ch === '"' || ch === "'") {
          quote = ch;
          wasQuoted = true;
          continue;
        }
        if (/\s/.test(ch)) {
          if (cur.length > 0 || wasQuoted) {
            tokens.push({ value: cur, quoted: wasQuoted });
            cur = '';
            wasQuoted = false;
          }
          continue;
        }
        cur += ch;
      }
      if (quote) {
        throw new Error('Unclosed quote in command.');
      }
      if (cur.length > 0 || wasQuoted) {
        tokens.push({ value: cur, quoted: wasQuoted });
      }
      if (!tokens.length) return null;

      const method = tokens[0].value.toLowerCase();
      const params = tokens.slice(1).map((tok) => {
        if (tok.quoted) return tok.value;
        const v = tok.value;
        if (v === 'true') return true;
        if (v === 'false') return false;
        if (v === 'null') return null;
        if (/^-?(0|[1-9]\d*)(\.\d+)?$/.test(v)) return Number(v);
        if ((v.startsWith('{') && v.endsWith('}')) || (v.startsWith('[') && v.endsWith(']'))) {
          try {
            return JSON.parse(v);
          } catch (_e) {
            return v;
          }
        }
        return v;
      });
      return { method, params };
    }

    function runPreviewConsoleRpc(method, params) {
      if (method === 'help') {
        return [
          'Available PhoeniX Console RPC commands:',
          '  getinfo | getstakinginfo | getpeerinfo | getconnectioncount',
          '  getdifficulty | getcheckpoint | getmininginfo | getnettotals',
          '  getblockcount | getbestblockhash | getblockhash <height> | getblock <hash>',
          '  getrawmempool | getrawtransaction <txid> [verbose] | decoderawtransaction <hex>',
          '  createrawtransaction <inputs> <outputs> | signrawtransaction <hex> | sendrawtransaction <hex>',
          '  getbalance | listunspent | listtransactions [account] [count] | gettransaction <txid>',
          '  listreceivedbyaddress | listaddressgroupings | getnewaddress | validateaddress <addr>',
          '  dumpprivkey <addr> | importprivkey <wif> [label] [rescan] | dumpwallet <file> | importwallet <file> | backupwallet <file>',
          '  reservebalance [reserve] [amount] | settxfee <amount> | walletpassphrase <pass> <sec> [stakingonly] | walletlock',
          '  checkwallet | repairwallet | addnode <node> <add|remove|onetry> | getaddednodeinfo',
          '  signmessage <addr> <msg> | verifymessage <addr> <sig> <msg>',
          '',
          'Local console helpers: clear',
        ].join('\n');
      }
      if (method === 'getinfo') return state.info || {};
      if (method === 'getstakinginfo') return state.staking || {};
      if (method === 'getpeerinfo') return state.peers || [];
      if (method === 'getblockcount') return (state.info && state.info.blocks) || 0;
      if (method === 'getconnectioncount') return (state.info && state.info.connections) || 0;
      if (method === 'getdifficulty') return (state.info && state.info.difficulty) || {};
      if (method === 'getbalance') return (state.info && state.info.balance) || 0;
      if (method === 'listunspent') return state.utxos || [];
      if (method === 'listtransactions') return state.transactions || [];
      if (method === 'getbestblockhash') return '000000000019d6689c085ae165831e934ff763ae46a2a6c172b3f1b60a8ce26f';
      if (method === 'getblockhash') {
        return `0000000000000000000previewblockhash${String(params[0] ?? 0).padStart(10, '0')}`;
      }
      return `Preview mode: "${method}" is wired and will execute live against your local XCCX daemon.`;
    }

    async function executeConsoleCommand(rawLine) {
      const trimmed = (rawLine || '').trim();
      if (!trimmed) return;

      let parsed;
      try {
        parsed = parseConsoleCommandLine(trimmed);
      } catch (err) {
        appendConsoleEntry(trimmed, err instanceof Error ? err.message : 'Invalid command syntax.', 'error');
        return;
      }
      if (!parsed) return;

      const { method, params } = parsed;
      const isSensitive =
        method === 'walletpassphrase' || method === 'walletpassphrasechange' || method === 'importprivkey';
      const displayCmd = isSensitive ? `${method} ********` : trimmed;

      if (!isSensitive && (consoleHistory.length === 0 || consoleHistory[consoleHistory.length - 1] !== trimmed)) {
        consoleHistory.push(trimmed);
        if (consoleHistory.length > 100) consoleHistory.shift();
      }
      consoleHistIdx = consoleHistory.length;

      if (method === 'clear' || method === 'cls') {
        resetConsoleWelcome();
        return;
      }

      if (state.previewMode) {
        const mockRes = runPreviewConsoleRpc(method, params);
        const text = typeof mockRes === 'string' ? mockRes : JSON.stringify(mockRes, null, 2);
        appendConsoleEntry(displayCmd, text, '');
        return;
      }

      try {
        const result = await rpc(method, params);
        const text =
          result === null || result === undefined
            ? '(null)'
            : typeof result === 'string'
              ? result
              : JSON.stringify(result, null, 2);
        appendConsoleEntry(displayCmd, text, '');
        if (method === 'walletlock' || method === 'walletpassphrase' || method === 'reservebalance' || method === 'sendtoaddress') {
          refreshAll();
        }
      } catch (err) {
        appendConsoleEntry(displayCmd, err instanceof Error ? err.message : 'RPC error.', 'error');
      }
    }

    resetConsoleWelcome();

    if ($('btn-console-run')) {
      $('btn-console-run').addEventListener('click', () => {
        const inp = $('console-input');
        if (!inp) return;
        const val = inp.value;
        inp.value = '';
        executeConsoleCommand(val);
        inp.focus();
      });
    }

    if ($('btn-console-clear')) {
      $('btn-console-clear').addEventListener('click', () => {
        resetConsoleWelcome();
        const inp = $('console-input');
        if (inp) inp.focus();
      });
    }

    document.querySelectorAll('[data-console-cmd]').forEach((btn) => {
      btn.addEventListener('click', () => {
        const cmd = btn.getAttribute('data-console-cmd');
        if (cmd) executeConsoleCommand(cmd);
      });
    });

    if ($('console-input')) {
      $('console-input').addEventListener('keydown', (e) => {
        const inp = $('console-input');
        if (e.key === 'Enter') {
          e.preventDefault();
          const val = inp.value;
          inp.value = '';
          executeConsoleCommand(val);
        } else if (e.key === 'ArrowUp') {
          if (consoleHistory.length > 0) {
            e.preventDefault();
            consoleHistIdx = Math.max(0, consoleHistIdx - 1);
            inp.value = consoleHistory[consoleHistIdx] || '';
          }
        } else if (e.key === 'ArrowDown') {
          if (consoleHistory.length > 0) {
            e.preventDefault();
            consoleHistIdx = Math.min(consoleHistory.length, consoleHistIdx + 1);
            inp.value = consoleHistory[consoleHistIdx] || '';
          }
        } else if (e.ctrlKey && e.key.toLowerCase() === 'l') {
          e.preventDefault();
          resetConsoleWelcome();
        }
      });
    }

    // Address label editor
    $('form-label').addEventListener('submit', async (e) => {
      e.preventDefault();
      const addr = state.editingLabelAddr;
      if (!addr) return;
      const label = $('label-modal-input').value.trim();
      try {
        if (!state.previewMode) {
          const res = await apiPost('/api/labels', { address: addr, label });
          if (res && res.labels && typeof res.labels === 'object') {
            state.labels = res.labels;
          } else if (label) {
            state.labels[addr] = label;
          } else {
            delete state.labels[addr];
          }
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
          if (state.previewMode) {
            if (state.info) state.info.unlocked_until = 0;
            if (state.staking) state.staking.staking = false;
            showToast('Preview: wallet locked.', 'ok');
            renderAll();
            return;
          }
          await rpc('walletlock');
          showToast('Wallet locked.', 'ok');
          refreshAll();
        } catch (err) {
          showToast(err instanceof Error ? err.message : 'Failed to lock wallet.', 'err');
        }
      }
    });

    const submitUnlockWallet = async () => {
      const passphrase = $('unlock-passphrase').value;
      if (!passphrase) {
        showToast('Enter your wallet passphrase.', 'err');
        return;
      }
      const timeout = Math.max(15, parseInt($('unlock-timeout').value, 10) || 600);
      const stakingOnly = $('unlock-staking-only').checked;
      $('unlock-passphrase').value = '';
      try {
        if (state.previewMode) {
          if (state.info) state.info.unlocked_until = Math.floor(Date.now() / 1000) + timeout;
          if (state.staking) state.staking.staking = true;
          closeModal('modal-unlock');
          showToast(
            stakingOnly ? 'Preview: wallet unlocked for staking only.' : 'Preview: wallet unlocked.',
            'ok'
          );
          renderAll();
          return;
        }
        await rpc('walletpassphrase', [passphrase, timeout, stakingOnly]);
        closeModal('modal-unlock');
        showToast(stakingOnly ? 'Wallet unlocked for staking.' : 'Wallet unlocked.', 'ok');
        refreshAll();
      } catch (err) {
        showToast(err instanceof Error ? err.message : 'Unlock failed.', 'err');
      }
    };

    $('btn-unlock-submit').addEventListener('click', submitUnlockWallet);
    ['unlock-passphrase', 'unlock-timeout'].forEach((id) => {
      const el = $(id);
      if (el) {
        el.addEventListener('keydown', (e) => {
          if (e.key === 'Enter') {
            e.preventDefault();
            submitUnlockWallet();
          }
        });
      }
    });
    setSecretMasked($('unlock-passphrase'), true);

    // Coin Control modal & Send view wiring
    if ($('btn-open-coin-control')) {
      $('btn-open-coin-control').addEventListener('click', () => openCoinControlModal());
    }
    if ($('btn-cc-edit')) {
      $('btn-cc-edit').addEventListener('click', () => openCoinControlModal());
    }
    if ($('btn-cc-clear')) {
      $('btn-cc-clear').addEventListener('click', () => {
        state.coinControl.selectedKeys.clear();
        state.coinControl.changeAddress = '';
        renderSendCoinControlSummary();
        showToast('Coin Control cleared (automatic UTXO selection restored).', 'ok');
      });
    }
    if ($('btn-cc-use-max')) {
      $('btn-cc-use-max').addEventListener('click', () => {
        const plan = computeCoinControlPlan(state.coinControl.selectedKeys, 0);
        if (plan.maxSendSats > 0 && $('send-amount')) {
          $('send-amount').value = fromSats(plan.maxSendSats).toFixed(8);
          renderSendCoinControlSummary();
        } else {
          showToast('Selected UTXOs do not exceed the minimum network fee (0.01 XCCX).', 'err');
        }
      });
    }
    if ($('btn-cc-refresh')) {
      $('btn-cc-refresh').addEventListener('click', async () => {
        if (!state.previewMode) {
          await refreshAll();
        }
        renderCoinControlModal();
      });
    }
    if ($('cc-search')) {
      $('cc-search').addEventListener('input', (e) => {
        state.coinControl.search = e.target.value || '';
        renderCoinControlModal();
      });
    }
    if ($('cc-sort')) {
      $('cc-sort').addEventListener('change', (e) => {
        state.coinControl.sort = e.target.value || 'amount-desc';
        renderCoinControlModal();
      });
    }
    if ($('cc-mode-tree')) {
      $('cc-mode-tree').addEventListener('change', () => {
        if ($('cc-mode-tree').checked) {
          state.coinControl.viewMode = 'tree';
          renderCoinControlModal();
        }
      });
    }
    if ($('cc-mode-list')) {
      $('cc-mode-list').addEventListener('change', () => {
        if ($('cc-mode-list').checked) {
          state.coinControl.viewMode = 'list';
          renderCoinControlModal();
        }
      });
    }
    if ($('cc-check-all')) {
      $('cc-check-all').addEventListener('change', (e) => {
        const visible = getFilteredSortedCoinControlUtxos();
        if (e.target.checked) {
          visible.forEach((u) => state.coinControl.draftKeys.add(utxoOutpointKey(u)));
        } else {
          visible.forEach((u) => state.coinControl.draftKeys.delete(utxoOutpointKey(u)));
        }
        renderCoinControlModal();
      });
    }
    if ($('btn-cc-toggle-all')) {
      $('btn-cc-toggle-all').addEventListener('click', () => {
        const visible = getFilteredSortedCoinControlUtxos();
        const allSelected =
          visible.length > 0 && visible.every((u) => state.coinControl.draftKeys.has(utxoOutpointKey(u)));
        if (allSelected) {
          visible.forEach((u) => state.coinControl.draftKeys.delete(utxoOutpointKey(u)));
        } else {
          visible.forEach((u) => state.coinControl.draftKeys.add(utxoOutpointKey(u)));
        }
        renderCoinControlModal();
      });
    }
    if ($('btn-cc-select-mature')) {
      $('btn-cc-select-mature').addEventListener('click', () => {
        const nowSec = Math.floor(Date.now() / 1000);
        state.coinControl.draftKeys.clear();
        getFilteredSortedCoinControlUtxos(nowSec).forEach((u) => {
          if (getUtxoStakeMaturity(u, nowSec).mature) {
            state.coinControl.draftKeys.add(utxoOutpointKey(u));
          }
        });
        renderCoinControlModal();
      });
    }
    if ($('btn-cc-change-clear')) {
      $('btn-cc-change-clear').addEventListener('click', () => {
        if ($('cc-change-addr')) $('cc-change-addr').value = '';
      });
    }
    if ($('btn-cc-apply')) {
      $('btn-cc-apply').addEventListener('click', () => applyCoinControlSelection(false));
    }
    if ($('btn-cc-apply-max')) {
      $('btn-cc-apply-max').addEventListener('click', () => applyCoinControlSelection(true));
    }
    if ($('send-amount')) {
      $('send-amount').addEventListener('input', () => renderSendCoinControlSummary());
    }
    $('form-send').addEventListener('reset', () => {
      state.coinControl.selectedKeys.clear();
      state.coinControl.changeAddress = '';
      window.setTimeout(() => {
        const hint = $('send-addr-status');
        if (hint) {
          hint.textContent = 'Validated locally via daemon before sending.';
          hint.className = 'field-hint';
        }
        renderSendCoinControlSummary();
      }, 0);
    });

    // Validate address
    $('btn-validate-addr').addEventListener('click', async () => {
      const addr = $('send-address').value.trim();
      if (!addr) return;
      if (state.previewMode) {
        const ok = /^[1-9A-HJ-NP-Za-km-z]{26,38}$/.test(addr);
        const hint = $('send-addr-status');
        hint.textContent = ok
          ? 'Preview: Valid XCCX address format.'
          : 'Preview: Invalid Base58 address format.';
        hint.className = `field-hint ${ok ? 'status-ok' : 'status-err'}`;
        return;
      }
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
      if (!state.previewMode) {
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
      }

      const cc = state.coinControl;
      const useCoinControl = cc.selectedKeys.size > 0;
      let ccPlan = null;
      let customChangeAddr = '';

      if (useCoinControl) {
        ccPlan = computeCoinControlPlan(cc.selectedKeys, amount);
        if (!ccPlan.utxos.length) {
          showToast('Selected UTXOs are no longer available. Please re-select inputs in Coin Control.', 'err');
          renderSendCoinControlSummary();
          return;
        }
        if (ccPlan.insufficient) {
          showToast(
            `Selected UTXOs (${fmtAmount(fromSats(ccPlan.totalSats), 8)} XCCX) cannot cover amount + network fee (${fmtAmount(fromSats(ccPlan.feeSats), 8)} XCCX).`,
            'err'
          );
          return;
        }
        customChangeAddr = (cc.changeAddress || '').trim();
        if (ccPlan.changeSats > 0 && customChangeAddr) {
          if (customChangeAddr === address) {
            showToast('Custom change address cannot be the same as the recipient address.', 'err');
            return;
          }
          if (!state.previewMode) {
            try {
              const validChg = await rpc('validateaddress', [customChangeAddr]);
              if (!validChg || !validChg.isvalid) {
                showToast('Daemon rejected your custom Coin Control change address as invalid.', 'err');
                return;
              }
            } catch (err) {
              showToast(err instanceof Error ? err.message : 'Change address validation failed.', 'err');
              return;
            }
          }
        }
      }

      state.pendingSend = {
        address,
        amount: fromSats(toSats(amount)),
        comment,
        useCoinControl,
        ccPlan,
        customChangeAddr,
      };
      const lbl = getAddressLabel(address);
      $('confirm-send-addr').textContent = lbl ? `${lbl} (${address})` : address;
      $('confirm-send-amount').textContent = `${fmtAmount(fromSats(toSats(amount)), 8)} XCCX`;
      $('confirm-send-comment').textContent = comment || '(None)';

      const inputsRow = $('confirm-send-inputs-row');
      const feeRow = $('confirm-send-fee-row');
      const changeRow = $('confirm-send-change-row');
      if (useCoinControl && ccPlan) {
        if (inputsRow) inputsRow.hidden = false;
        if (feeRow) feeRow.hidden = false;
        if (changeRow) changeRow.hidden = false;
        $('confirm-send-inputs').textContent = `${ccPlan.utxos.length} UTXO${ccPlan.utxos.length === 1 ? '' : 's'} (${fmtAmount(fromSats(ccPlan.totalSats), 8)} XCCX)`;
        $('confirm-send-fee').textContent =
          ccPlan.dustAbsorbedSats > 0
            ? `${fmtAmount(fromSats(ccPlan.feeSats), 8)} XCCX (incl. ${fmtAmount(fromSats(ccPlan.dustAbsorbedSats), 8)} dust)`
            : `${fmtAmount(fromSats(ccPlan.feeSats), 8)} XCCX (~${ccPlan.estBytes} B)`;
        $('confirm-send-change').textContent =
          ccPlan.changeSats > 0
            ? `${fmtAmount(fromSats(ccPlan.changeSats), 8)} XCCX → ${customChangeAddr || 'New wallet change address'}`
            : 'None (exact spend)';
      } else {
        if (inputsRow) inputsRow.hidden = true;
        if (feeRow) feeRow.hidden = true;
        if (changeRow) changeRow.hidden = true;
      }

      openModal('modal-confirm-send');
    });

    async function buildSignAndBroadcastCoinControl(pending) {
      const { address, ccPlan, customChangeAddr } = pending;
      const inputs = ccPlan.utxos.map((u) => ({ txid: u.txid, vout: u.vout }));
      const totalSats = ccPlan.totalSats;
      const sendSats = ccPlan.sendSats;

      let changeAddr = customChangeAddr;
      let feeSats = ccPlan.feeSats;
      let changeSats = ccPlan.changeSats;

      const buildOutputs = async (cSats) => {
        const outs = {};
        outs[address] = fromSats(sendSats);
        if (cSats >= DUST_CHANGE_SATS) {
          if (!changeAddr) {
            changeAddr = String(await rpc('getnewaddress', [''])).trim();
            if (changeAddr === address) {
              changeAddr = String(await rpc('getnewaddress', [''])).trim();
            }
          }
          if (!changeAddr || changeAddr === address) {
            throw new Error('Unable to allocate a distinct wallet change address.');
          }
          outs[changeAddr] = fromSats(cSats);
        }
        return outs;
      };

      // Pass 1: build & sign to measure exact serialized transaction size
      let outputs = await buildOutputs(changeSats);
      let rawHex = String(await rpc('createrawtransaction', [inputs, outputs]));
      let signed = await rpc('signrawtransaction', [rawHex]);
      if (!signed || !signed.complete || typeof signed.hex !== 'string') {
        throw new Error(
          'Transaction could not be signed completely. Ensure wallet is unlocked for spending (not staking-only).'
        );
      }

      // Pass 2: verify exact byte length against XCCX MIN_TX_FEE per 1000B and re-sign if boundary crossed
      const exactBytes = Math.ceil(signed.hex.length / 2);
      const exactMinFeeSats = computeMinFeeSatsForBytes(exactBytes);
      if (exactMinFeeSats > feeSats) {
        const rem = totalSats - sendSats - exactMinFeeSats;
        if (rem < 0) {
          throw new Error(
            `Signed transaction is ${exactBytes} bytes and requires ${fmtAmount(fromSats(exactMinFeeSats), 8)} XCCX fee. Reduce send amount or add another UTXO.`
          );
        }
        changeSats = rem >= DUST_CHANGE_SATS ? rem : 0;
        outputs = await buildOutputs(changeSats);
        rawHex = String(await rpc('createrawtransaction', [inputs, outputs]));
        signed = await rpc('signrawtransaction', [rawHex]);
        if (!signed || !signed.complete || typeof signed.hex !== 'string') {
          throw new Error('Failed to re-sign adjusted Coin Control transaction.');
        }
      }

      return await rpc('sendrawtransaction', [signed.hex]);
    }

    $('btn-confirm-send-exec').addEventListener('click', async () => {
      if (!state.pendingSend) return;
      const pending = state.pendingSend;
      const execBtn = $('btn-confirm-send-exec');
      execBtn.disabled = true;
      execBtn.textContent = 'Broadcasting…';

      try {
        let txid;
        if (state.previewMode) {
          txid = 'preview9f4c2e1b8a7d6c5e4f3a2b1c0d9e8f7a6b5c4d3e2f1a0b9c8d7e6f5a4b3c2';
        } else if (pending.useCoinControl && pending.ccPlan) {
          txid = await buildSignAndBroadcastCoinControl(pending);
        } else {
          const params = pending.comment
            ? [pending.address, pending.amount, pending.comment]
            : [pending.address, pending.amount];
          txid = await rpc('sendtoaddress', params);
        }
        closeModal('modal-confirm-send');
        state.pendingSend = null;
        state.coinControl.selectedKeys.clear();
        state.coinControl.changeAddress = '';
        $('form-send').reset();
        renderSendCoinControlSummary();
        showToast(
          `${state.previewMode ? 'Preview simulated' : 'Broadcast succeeded'} · txid ${shortHash(String(txid || ''), 12, 8)}`,
          'ok'
        );
        if (!state.previewMode) {
          refreshAll();
        }
      } catch (err) {
        showToast(err instanceof Error ? err.message : 'Send failed.', 'err');
      } finally {
        execBtn.disabled = false;
        execBtn.textContent = 'Broadcast Payment';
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

    if ($('utxo-sort')) {
      $('utxo-sort').addEventListener('change', (e) => {
        state.utxoSort = e.target.value || 'maturity-desc';
        renderStakingView();
      });
    }

    // Console sub-tabs (RPC Console <-> blockchaincoinx.conf Editor)
    function updateConfDirtyUi() {
      const editor = $('conf-editor');
      const dirty = Boolean(editor && editor.value !== state.conf.originalContent);
      state.conf.dirty = dirty;
      const badge = $('conf-dirty-badge');
      if (badge) badge.hidden = !dirty;
    }

    async function loadConfigEditor(force) {
      if (state.conf.loaded && !force) return;
      const pathEl = $('conf-file-path');
      const editor = $('conf-editor');
      const statusEl = $('conf-status-hint');
      if (pathEl) pathEl.textContent = 'Loading blockchaincoinx.conf…';

      if (state.previewMode) {
        state.conf.loaded = true;
        state.conf.path = 'E:\\PhoeniX\\xccx-phoenix\\blockchaincoinx.conf (Preview)';
        state.conf.originalContent = state.conf.previewContent;
        state.conf.canAutoRestart = true;
        if (pathEl) pathEl.textContent = state.conf.path;
        if (editor) editor.value = state.conf.originalContent;
        if (statusEl) {
          statusEl.textContent =
            'Preview mode: edits save in memory. On your USB wallet, saves atomically with a .bak backup copy.';
        }
        updateConfDirtyUi();
        return;
      }

      try {
        const res = await apiPost('/api/config/read', {});
        state.conf.loaded = true;
        state.conf.path = String(res.path || 'blockchaincoinx.conf');
        state.conf.originalContent = typeof res.content === 'string' ? res.content : '';
        state.conf.canAutoRestart = res.canAutoRestart !== false;
        if (pathEl) {
          pathEl.textContent = res.exists
            ? state.conf.path
            : `${state.conf.path} (new file — will be created on Save)`;
        }
        if (editor) editor.value = state.conf.originalContent;
        if (statusEl) {
          statusEl.textContent = state.conf.canAutoRestart
            ? 'Saves atomically with a .bak backup. Click Save & Safe Restart to flush wallet.dat & LevelDB and relaunch automatically.'
            : 'Saves atomically with a .bak backup. Safe Restart flushes & stops the daemon cleanly so you can relaunch via launch-phoenix.bat.';
        }
        updateConfDirtyUi();
      } catch (err) {
        const msg = err instanceof Error ? err.message : 'Unable to read blockchaincoinx.conf.';
        if (pathEl) pathEl.textContent = msg;
        showToast(msg, 'err');
      }
    }

    async function saveConfigEditor() {
      const editor = $('conf-editor');
      if (!editor) return false;
      const content = editor.value;
      const saveBtn = $('btn-conf-save');
      if (saveBtn) saveBtn.disabled = true;

      try {
        if (state.previewMode) {
          state.conf.previewContent = content;
          state.conf.originalContent = content;
          updateConfDirtyUi();
          showToast('Preview: saved blockchaincoinx.conf.', 'ok');
          return true;
        }
        const res = await apiPost('/api/config/write', { content });
        state.conf.originalContent = content;
        updateConfDirtyUi();
        const statusEl = $('conf-status-hint');
        if (statusEl) {
          statusEl.textContent = `${res.message || 'Saved blockchaincoinx.conf.'} Click Safe Restart to apply changes.`;
        }
        showToast(res.message || 'Saved blockchaincoinx.conf.', 'ok');
        return true;
      } catch (err) {
        showToast(err instanceof Error ? err.message : 'Failed to save blockchaincoinx.conf.', 'err');
        return false;
      } finally {
        if (saveBtn) saveBtn.disabled = false;
      }
    }

    function openSafeRestartModal(saveFirst) {
      state.conf.pendingSaveBeforeRestart = Boolean(saveFirst);
      const summary = $('restart-modal-summary');
      const btn = $('btn-confirm-restart');
      if (summary) {
        summary.textContent = saveFirst
          ? state.conf.canAutoRestart
            ? 'PhoeniX will save blockchaincoinx.conf (with a .bak backup), flush wallet.dat & LevelDB cleanly, wait for the daemon to exit, and relaunch automatically.'
            : 'PhoeniX will save blockchaincoinx.conf (with a .bak backup) and flush & stop the daemon cleanly so you can relaunch via launch-phoenix.bat.'
          : state.conf.canAutoRestart
            ? 'PhoeniX will flush wallet.dat & LevelDB cleanly, wait for the daemon to exit, and relaunch automatically with your saved blockchaincoinx.conf.'
            : 'PhoeniX will flush & stop the daemon cleanly so you can relaunch via launch-phoenix.bat.';
      }
      if (btn) {
        btn.textContent = saveFirst ? 'Save & Restart Safely' : 'Confirm Safe Restart';
      }
      openModal('modal-confirm-restart');
    }

    document.querySelectorAll('[data-console-tab]').forEach((tabBtn) => {
      tabBtn.addEventListener('click', () => {
        const nextTab = tabBtn.dataset.consoleTab === 'conf' ? 'conf' : 'rpc';
        state.consoleTab = nextTab;
        document.querySelectorAll('[data-console-tab]').forEach((b) => {
          const active = b.dataset.consoleTab === nextTab;
          b.classList.toggle('is-active', active);
          b.setAttribute('aria-selected', active ? 'true' : 'false');
        });
        if ($('console-pane-rpc')) $('console-pane-rpc').hidden = nextTab !== 'rpc';
        if ($('console-pane-conf')) $('console-pane-conf').hidden = nextTab !== 'conf';
        if (nextTab === 'conf') {
          loadConfigEditor(false);
        }
      });
    });

    if ($('conf-editor')) {
      $('conf-editor').addEventListener('input', () => updateConfDirtyUi());
    }
    if ($('btn-conf-reload')) {
      $('btn-conf-reload').addEventListener('click', () => loadConfigEditor(true));
    }
    if ($('btn-conf-save')) {
      $('btn-conf-save').addEventListener('click', () => saveConfigEditor());
    }
    if ($('btn-conf-save-restart')) {
      $('btn-conf-save-restart').addEventListener('click', () => openSafeRestartModal(true));
    }
    if ($('btn-conf-restart-only')) {
      $('btn-conf-restart-only').addEventListener('click', () => openSafeRestartModal(false));
    }
    document.querySelectorAll('[data-conf-snippet]').forEach((chip) => {
      chip.addEventListener('click', () => {
        const snippet = chip.dataset.confSnippet || '';
        const editor = $('conf-editor');
        if (!snippet || !editor) return;
        const cur = editor.value || '';
        const prefix = cur.length > 0 && !cur.endsWith('\n') ? '\n' : '';
        editor.value = `${cur}${prefix}${snippet}\n`;
        updateConfDirtyUi();
        editor.focus();
        editor.selectionStart = editor.selectionEnd = editor.value.length;
      });
    });

    if ($('btn-confirm-restart')) {
      $('btn-confirm-restart').addEventListener('click', async () => {
        const execBtn = $('btn-confirm-restart');
        execBtn.disabled = true;
        execBtn.textContent = 'Restarting…';
        try {
          if (state.conf.pendingSaveBeforeRestart) {
            const ok = await saveConfigEditor();
            if (!ok) {
              execBtn.disabled = false;
              execBtn.textContent = 'Save & Restart Safely';
              return;
            }
          }
          if (state.previewMode) {
            closeModal('modal-confirm-restart');
            showToast('Preview: Daemon flushed wallet.dat & relaunched with updated blockchaincoinx.conf.', 'ok');
            execBtn.disabled = false;
            execBtn.textContent = 'Confirm Safe Restart';
            return;
          }
          const res = await apiPost('/api/restart', { confirm: true });
          closeModal('modal-confirm-restart');
          state.shuttingDown = true;
          state.connected = false;
          if (state.pollTimer) window.clearInterval(state.pollTimer);
          $('sidebar-conn-state').textContent = res.manualRelaunch ? 'Stopped' : 'Restarting…';
          $('connection-banner').hidden = false;
          $('connection-banner-title').textContent = res.manualRelaunch
            ? 'Daemon Stopped Safely — Reopen PhoeniX'
            : 'Safe Restart In Progress — Do Not Unplug USB';
          $('connection-banner-text').textContent =
            res.message ||
            'Flushing wallet.dat & LevelDB cleanly. A fresh PhoeniX wallet window will open automatically once the daemon restarts.';
          showToast(res.message || 'Safe restart initiated.', 'ok');
        } catch (err) {
          showToast(err instanceof Error ? err.message : 'Safe restart failed.', 'err');
        } finally {
          execBtn.disabled = false;
          execBtn.textContent = 'Confirm Safe Restart';
        }
      });
    }

    // Global Right-Click Context Menu for copying any XCCX address (and optional txid)
    const ctxMenu = $('addr-context-menu');
    const XCCX_ADDR_REGEX = /\b[BXx][1-9A-HJ-NP-Za-km-z]{25,36}\b/;

    function hideAddressContextMenu() {
      if (ctxMenu) ctxMenu.hidden = true;
      state.contextMenu.address = '';
      state.contextMenu.txid = '';
    }

    function extractAddressFromRightClickTarget(target) {
      if (!target || !(target instanceof Element)) return { address: '', txid: '' };
      // Let native copy/paste context menu work cleanly inside editable inputs/textareas
      if (target.closest('input, textarea, [contenteditable="true"]')) {
        return { address: '', txid: '' };
      }
      const addrNode = target.closest('[data-copy-address]');
      const txNode = target.closest('[data-copy-txid]');
      let address = addrNode ? String(addrNode.dataset.copyAddress || '').trim() : '';
      const txid = txNode ? String(txNode.dataset.copyTxid || '').trim() : '';

      if (!address) {
        const sel = window.getSelection ? String(window.getSelection()).trim() : '';
        const selMatch = sel.match(XCCX_ADDR_REGEX);
        if (selMatch) {
          address = selMatch[0];
        } else {
          const text = String(target.textContent || '');
          if (text.length <= 256) {
            const match = text.match(XCCX_ADDR_REGEX);
            if (match) address = match[0];
          }
        }
      }
      return { address, txid };
    }

    document.addEventListener('contextmenu', (e) => {
      if (!ctxMenu) return;
      const found = extractAddressFromRightClickTarget(e.target);
      if (!found.address && !found.txid) {
        hideAddressContextMenu();
        return;
      }
      e.preventDefault();
      state.contextMenu.address = found.address;
      state.contextMenu.txid = found.txid;

      const copyAddrBtn = $('ctx-copy-address');
      const editLblBtn = $('ctx-edit-label');
      const copyTxBtn = $('ctx-copy-txid');
      if (copyAddrBtn) copyAddrBtn.hidden = !found.address;
      if (editLblBtn) editLblBtn.hidden = !found.address;
      if (copyTxBtn) copyTxBtn.hidden = !found.txid;

      ctxMenu.hidden = false;
      const menuW = ctxMenu.offsetWidth || 190;
      const menuH = ctxMenu.offsetHeight || 96;
      const x = Math.max(8, Math.min(e.clientX, window.innerWidth - menuW - 8));
      const y = Math.max(8, Math.min(e.clientY, window.innerHeight - menuH - 8));
      ctxMenu.style.left = `${x}px`;
      ctxMenu.style.top = `${y}px`;
    });

    document.addEventListener('click', (e) => {
      if (ctxMenu && !ctxMenu.hidden && !ctxMenu.contains(e.target)) {
        hideAddressContextMenu();
      }
    });
    document.addEventListener('keydown', (e) => {
      if (e.key === 'Escape' && ctxMenu && !ctxMenu.hidden) {
        hideAddressContextMenu();
      }
    });
    window.addEventListener('scroll', hideAddressContextMenu, true);
    window.addEventListener('blur', hideAddressContextMenu);

    if ($('ctx-copy-address')) {
      $('ctx-copy-address').addEventListener('click', () => {
        const addr = state.contextMenu.address;
        hideAddressContextMenu();
        if (addr) copyText(addr, 'address');
      });
    }
    if ($('ctx-edit-label')) {
      $('ctx-edit-label').addEventListener('click', () => {
        const addr = state.contextMenu.address;
        hideAddressContextMenu();
        if (addr) openLabelModal(addr);
      });
    }
    if ($('ctx-copy-txid')) {
      $('ctx-copy-txid').addEventListener('click', () => {
        const txid = state.contextMenu.txid;
        hideAddressContextMenu();
        if (txid) copyText(txid, 'transaction ID');
      });
    }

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
