/*
 * Minimal zero-dependency offline QR Code SVG generator (Byte mode, ECC Level M, Versions 1-4).
 * Covers all BlockChainCoinX Base58 addresses (34 chars, Version 3 = 42 byte capacity at ECC M).
 */
(function (global) {
  'use strict';

  const EXP = new Uint8Array(512);
  const LOG = new Uint8Array(256);
  (function initGF() {
    let x = 1;
    for (let i = 0; i < 255; i++) {
      EXP[i] = x;
      LOG[x] = i;
      x <<= 1;
      if (x & 0x100) x ^= 0x11d;
    }
    for (let i = 255; i < 512; i++) EXP[i] = EXP[i - 255];
  })();

  function gfMul(a, b) {
    return a === 0 || b === 0 ? 0 : EXP[LOG[a] + LOG[b]];
  }

  function rsGenerator(ecCount) {
    let poly = [1];
    for (let i = 0; i < ecCount; i++) {
      const next = new Array(poly.length + 1).fill(0);
      for (let j = 0; j < poly.length; j++) {
        next[j] ^= poly[j];
        next[j + 1] ^= gfMul(poly[j], EXP[i]);
      }
      poly = next;
    }
    return poly;
  }

  function rsCompute(data, ecCount) {
    const gen = rsGenerator(ecCount);
    const buf = data.concat(new Array(ecCount).fill(0));
    for (let i = 0; i < data.length; i++) {
      const factor = buf[i];
      if (factor !== 0) {
        for (let j = 0; j < gen.length; j++) {
          buf[i + j] ^= gfMul(gen[j], factor);
        }
      }
    }
    return buf.slice(data.length);
  }

  // Version tables for ECC Level M (single block for V1-V3, 2 blocks for V4)
  const VERSIONS = [
    { v: 1, size: 21, dataBytes: 16, ecPerBlock: 10, blocks: 1, align: [] },
    { v: 2, size: 25, dataBytes: 28, ecPerBlock: 16, blocks: 1, align: [6, 18] },
    { v: 3, size: 29, dataBytes: 44, ecPerBlock: 26, blocks: 1, align: [6, 22] },
    { v: 4, size: 33, dataBytes: 64, ecPerBlock: 18, blocks: 2, align: [6, 26] },
  ];

  function encodeMatrix(text) {
    const bytes = Array.from(new TextEncoder().encode(text));
    const spec = VERSIONS.find((s) => bytes.length + 2 <= s.dataBytes);
    if (!spec) return null;

    // Bit buffer: Mode 0100 (byte), 8-bit length, payload, terminator, pad
    const bits = [];
    const pushBits = (val, len) => {
      for (let i = len - 1; i >= 0; i--) bits.push((val >> i) & 1);
    };
    pushBits(0b0100, 4);
    pushBits(bytes.length, 8);
    for (const b of bytes) pushBits(b, 8);
    const maxBits = spec.dataBytes * 8;
    const term = Math.min(4, maxBits - bits.length);
    pushBits(0, term);
    while (bits.length % 8 !== 0) bits.push(0);

    const codewords = [];
    for (let i = 0; i < bits.length; i += 8) {
      let b = 0;
      for (let j = 0; j < 8; j++) b = (b << 1) | bits[i + j];
      codewords.push(b);
    }
    const padBytes = [0xec, 0x11];
    let p = 0;
    while (codewords.length < spec.dataBytes) {
      codewords.push(padBytes[p % 2]);
      p++;
    }

    // Split into blocks & compute Reed-Solomon EC
    const blockSize = spec.dataBytes / spec.blocks;
    const dataBlocks = [];
    const ecBlocks = [];
    for (let b = 0; b < spec.blocks; b++) {
      const slice = codewords.slice(b * blockSize, (b + 1) * blockSize);
      dataBlocks.push(slice);
      ecBlocks.push(rsCompute(slice, spec.ecPerBlock));
    }

    const interleaved = [];
    for (let i = 0; i < blockSize; i++) {
      for (let b = 0; b < spec.blocks; b++) interleaved.push(dataBlocks[b][i]);
    }
    for (let i = 0; i < spec.ecPerBlock; i++) {
      for (let b = 0; b < spec.blocks; b++) interleaved.push(ecBlocks[b][i]);
    }

    const N = spec.size;
    const grid = Array.from({ length: N }, () => new Int8Array(N)); // 0 empty, 1 white, 2 black
    const reserved = Array.from({ length: N }, () => new Uint8Array(N));

    function setMod(r, c, dark, isFunc) {
      if (r < 0 || c < 0 || r >= N || c >= N) return;
      grid[r][c] = dark ? 2 : 1;
      if (isFunc) reserved[r][c] = 1;
    }

    function drawFinder(top, left) {
      for (let r = -1; r <= 7; r++) {
        for (let c = -1; c <= 7; c++) {
          const dark =
            r >= 0 && r <= 6 && c >= 0 && c <= 6 &&
            (r === 0 || r === 6 || c === 0 || c === 6 || (r >= 2 && r <= 4 && c >= 2 && c <= 4));
          setMod(top + r, left + c, dark, true);
        }
      }
    }

    drawFinder(0, 0);
    drawFinder(0, N - 7);
    drawFinder(N - 7, 0);

    // Timing patterns
    for (let i = 8; i < N - 8; i++) {
      setMod(6, i, i % 2 === 0, true);
      setMod(i, 6, i % 2 === 0, true);
    }

    // Alignment patterns
    for (const r of spec.align) {
      for (const c of spec.align) {
        if (reserved[r][c]) continue;
        for (let dr = -2; dr <= 2; dr++) {
          for (let dc = -2; dc <= 2; dc++) {
            const dark = Math.max(Math.abs(dr), Math.abs(dc)) !== 1;
            setMod(r + dr, c + dc, dark, true);
          }
        }
      }
    }

    // Dark module & reserve format info areas
    setMod(N - 8, 8, true, true);
    for (let i = 0; i < 9; i++) {
      if (!reserved[8][i]) reserved[8][i] = 1;
      if (!reserved[i][8]) reserved[i][8] = 1;
    }
    for (let i = 0; i < 8; i++) {
      reserved[8][N - 1 - i] = 1;
      reserved[N - 1 - i][8] = 1;
    }

    // Place data bits with mask 0 ((r + c) % 2 === 0)
    const msgBits = [];
    for (const cw of interleaved) {
      for (let i = 7; i >= 0; i--) msgBits.push((cw >> i) & 1);
    }

    let bitIdx = 0;
    let upward = true;
    for (let col = N - 1; col > 0; col -= 2) {
      if (col === 6) col--;
      for (let step = 0; step < N; step++) {
        const row = upward ? N - 1 - step : step;
        for (let dc = 0; dc < 2; dc++) {
          const c = col - dc;
          if (reserved[row][c]) continue;
          const raw = bitIdx < msgBits.length ? msgBits[bitIdx++] : 0;
          const masked = raw ^ (((row + c) % 2 === 0) ? 1 : 0);
          setMod(row, c, masked === 1, false);
        }
      }
      upward = !upward;
    }

    // Format info for ECC Level M (00) + Mask 0 (000) -> BCH(15,5) + XOR 0x5412 = 0x5412
    const fmt = 0x5412;
    const fmtBits = [];
    for (let i = 14; i >= 0; i--) fmtBits.push((fmt >> i) & 1);
    const coords1 = [
      [8, 0], [8, 1], [8, 2], [8, 3], [8, 4], [8, 5], [8, 7], [8, 8],
      [7, 8], [5, 8], [4, 8], [3, 8], [2, 8], [1, 8], [0, 8],
    ];
    for (let i = 0; i < 15; i++) {
      setMod(coords1[i][0], coords1[i][1], fmtBits[i] === 1, true);
    }
    for (let i = 0; i < 8; i++) {
      setMod(8, N - 1 - i, fmtBits[14 - i] === 1, true);
    }
    for (let i = 0; i < 7; i++) {
      setMod(N - 7 + i, 8, fmtBits[6 - i] === 1, true);
    }

    return { size: N, grid };
  }

  function createQrSvgElement(text, pixelSize) {
    const encoded = encodeMatrix(text);
    if (!encoded) return null;
    const ns = 'http://www.w3.org/2000/svg';
    const quiet = 2;
    const total = encoded.size + quiet * 2;
    const svg = document.createElementNS(ns, 'svg');
    svg.setAttribute('width', String(pixelSize || 196));
    svg.setAttribute('height', String(pixelSize || 196));
    svg.setAttribute('viewBox', `0 0 ${total} ${total}`);
    svg.setAttribute('role', 'img');
    svg.setAttribute('aria-label', 'Address QR code');

    const bg = document.createElementNS(ns, 'rect');
    bg.setAttribute('width', String(total));
    bg.setAttribute('height', String(total));
    bg.setAttribute('fill', '#ffffff');
    svg.appendChild(bg);

    const paths = [];
    for (let r = 0; r < encoded.size; r++) {
      for (let c = 0; c < encoded.size; c++) {
        if (encoded.grid[r][c] === 2) {
          paths.push(`M${c + quiet},${r + quiet}h1v1h-1z`);
        }
      }
    }
    const path = document.createElementNS(ns, 'path');
    path.setAttribute('d', paths.join(''));
    path.setAttribute('fill', '#0b101b');
    svg.appendChild(path);
    return svg;
  }

  global.PhoenixQR = { createQrSvgElement };
})(window);
