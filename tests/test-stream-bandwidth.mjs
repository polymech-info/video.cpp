#!/usr/bin/env node
// Live adaptive-downsampling bandwidth emulation harness against
// `tanit-cli video stream --server` (same VideoStreamHost + StreamSession
// as the desktop node `/v1/video/*` routes).

import { spawn } from 'node:child_process';
import http from 'node:http';
import path from 'node:path';
import fs from 'node:fs';
import { fileURLToPath } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(__dirname, '..', '..', '..');

function resolveCli() {
  const candidates = [
    process.env.TANIT_CLI,
    path.join(REPO_ROOT, 'dist', 'win-x64', 'tanit-cli.exe'),
    path.join(REPO_ROOT, 'build', 'release-debug', 'tanit-cli.exe'),
    'tanit-cli.exe',
  ].filter(Boolean);
  for (const c of candidates) {
    if (c === 'tanit-cli.exe' || fs.existsSync(c)) return c;
  }
  return 'tanit-cli.exe';
}

function assert(cond, msg) {
  if (!cond) throw new Error(`FAIL: ${msg}`);
}

function parseJpegSof(buf) {
  if (!buf || buf.length < 4 || buf[0] !== 0xff || buf[1] !== 0xd8) return null;
  let i = 2;
  while (i + 4 <= buf.length) {
    while (i < buf.length && buf[i] !== 0xff) i++;
    while (i < buf.length && buf[i] === 0xff) i++;
    if (i >= buf.length) return null;
    const marker = buf[i++];
    if (marker === 0xd9 || marker === 0xda) return null;
    if (i + 2 > buf.length) return null;
    const len = (buf[i] << 8) | buf[i + 1];
    if (len < 2 || i + len > buf.length) return null;
    const isSof =
      (marker >= 0xc0 && marker <= 0xc3) ||
      (marker >= 0xc5 && marker <= 0xc7) ||
      (marker >= 0xc9 && marker <= 0xcb) ||
      (marker >= 0xcd && marker <= 0xcf);
    if (isSof && len >= 7) {
      const height = (buf[i + 3] << 8) | buf[i + 4];
      const width = (buf[i + 5] << 8) | buf[i + 6];
      return { width, height };
    }
    i += len;
  }
  return null;
}

function httpGet(url) {
  return new Promise((resolve, reject) => {
    const req = http.get(url, (res) => {
      const chunks = [];
      res.on('data', (c) => chunks.push(c));
      res.on('end', () => resolve({
        status: res.statusCode,
        headers: res.headers,
        body: Buffer.concat(chunks),
      }));
    });
    req.on('error', reject);
  });
}

async function startStreamServer(args) {
  const cli = resolveCli();
  const child = spawn(cli, ['video', 'stream', '--server', '--bind', '127.0.0.1', '--port', '0', '--json', ...args], {
    stdio: ['ignore', 'pipe', 'pipe'],
    windowsHide: true,
  });

  let stdout = '';
  let stderr = '';
  child.stderr.on('data', (d) => { stderr += d.toString(); });

  const status = await new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      child.kill();
      reject(new Error(`timeout starting video stream: ${stderr}`));
    }, 15000);

    child.stdout.on('data', (d) => {
      stdout += d.toString();
      try {
        const parsed = JSON.parse(stdout.trim());
        clearTimeout(timer);
        resolve(parsed);
      } catch {
        // wait for full JSON
      }
    });
    child.on('exit', (code) => {
      clearTimeout(timer);
      reject(new Error(`video stream exited early (${code}): ${stderr}`));
    });
  });

  return {
    status,
    url: status.url,
    stop: async () => {
      if (child.exitCode !== null) return;
      child.kill();
      await new Promise((r) => {
        const t = setTimeout(r, 2000);
        child.once('exit', () => { clearTimeout(t); r(); });
      });
    },
  };
}

// Reads `/mjpeg` with a mutable byte-rate cap (`capBytesPerSec`, 0 = unlimited).
// Emits parsed multipart frames and per-second telemetry.
function readMjpeg(url, getCapBytesPerSec, durationMs) {
  return new Promise((resolve, reject) => {
    const samples = [];
    let settled = false;
    let buf = Buffer.alloc(0);
    let lastSeq = -1;
    let winStart = Date.now();
    let winFrames = 0;
    let winBytes = 0;
    let winSkipped = 0;
    let lastMeta = {};
    let bucketBytes = 0;
    let bucketWindow = Date.now();
    let resumeTimer = null;

    const finish = (err) => {
      if (settled) return;
      settled = true;
      if (resumeTimer) clearTimeout(resumeTimer);
      req.destroy();
      if (err) reject(err);
      else resolve(samples);
    };

    const req = http.get(url, (res) => {
      if (res.statusCode !== 200) {
        finish(new Error(`MJPEG HTTP ${res.statusCode}`));
        return;
      }

      const stopTimer = setTimeout(() => {
        flushWindow(Date.now());
        finish(null);
      }, durationMs);

      function flushWindow(now) {
        if (winFrames === 0 && samples.length === 0) return;
        const dtSec = Math.max(0.001, (now - winStart) / 1000);
        samples.push({
          tMs: now - t0,
          capKBps: Math.round((getCapBytesPerSec() || 0) / 1024),
          deliveredFps: +(winFrames / dtSec).toFixed(1),
          kBps: +(winBytes / 1024 / dtSec).toFixed(1),
          skipped: winSkipped,
          rung: lastMeta.rung ?? -1,
          width: lastMeta.width ?? 0,
          height: lastMeta.height ?? 0,
          sourceWidth: lastMeta.sourceWidth ?? 0,
          sourceHeight: lastMeta.sourceHeight ?? 0,
          encodeUs: lastMeta.encodeUs ?? 0,
          writeUs: lastMeta.writeUs ?? 0,
        });
        winStart = now;
        winFrames = 0;
        winBytes = 0;
        winSkipped = 0;
      }

      const t0 = Date.now();

      res.on('data', (chunk) => {
        buf = Buffer.concat([buf, chunk]);
        while (true) {
          const bnd = buf.indexOf('--pmframe\r\n');
          if (bnd < 0) break;
          const hdrEnd = buf.indexOf('\r\n\r\n', bnd);
          if (hdrEnd < 0) break;
          const hdrText = buf.subarray(bnd + 11, hdrEnd).toString('ascii');
          const hdrs = {};
          for (const line of hdrText.split('\r\n')) {
            const idx = line.indexOf(':');
            if (idx > 0) hdrs[line.slice(0, idx).trim().toLowerCase()] = line.slice(idx + 1).trim();
          }
          const len = Number(hdrs['content-length'] || 0);
          const bodyStart = hdrEnd + 4;
          const partEnd = bodyStart + len + 2;
          if (buf.length < partEnd) break;

          const body = buf.subarray(bodyStart, bodyStart + len);
          buf = buf.subarray(partEnd);

          const seq = Number(hdrs['x-pm-sequence'] ?? -1);
          const skip = lastSeq >= 0 && seq > lastSeq + 1 ? (seq - lastSeq - 1) : 0;
          lastSeq = seq;
          winFrames += 1;
          winBytes += body.length;
          winSkipped += skip;
          lastMeta = {
            rung: Number(hdrs['x-pm-scale-rung'] ?? -1),
            width: Number(hdrs['x-pm-width'] ?? 0),
            height: Number(hdrs['x-pm-height'] ?? 0),
            sourceWidth: Number(hdrs['x-pm-source-width'] ?? 0),
            sourceHeight: Number(hdrs['x-pm-source-height'] ?? 0),
            encodeUs: Number(hdrs['x-pm-encode-us'] ?? 0),
            writeUs: Number(hdrs['x-pm-previous-write-us'] ?? 0),
          };
        }

        const now = Date.now();
        if (now - winStart >= 1000) flushWindow(now);

        const cap = getCapBytesPerSec();
        if (cap > 0) {
          if (now - bucketWindow >= 200) {
            bucketWindow = now;
            bucketBytes = 0;
          }
          bucketBytes += chunk.length;
          const allowed = (cap * 200) / 1000;
          if (bucketBytes > allowed) {
            const waitMs = Math.min(800, Math.ceil(((bucketBytes - allowed) / cap) * 1000));
            res.pause();
            if (resumeTimer) clearTimeout(resumeTimer);
            resumeTimer = setTimeout(() => {
              bucketWindow = Date.now();
              bucketBytes = 0;
              res.resume();
            }, waitMs);
          }
        }
      });

      res.on('end', () => { clearTimeout(stopTimer); flushWindow(Date.now()); finish(null); });
      res.on('error', (err) => { clearTimeout(stopTimer); finish(err); });
    });

    req.on('error', (err) => {
      if (!settled) finish(err);
    });
  });
}

function printTable(title, samples) {
  console.log(`\n=== ${title} ===`);
  console.log('t(ms)  cap(KB/s)  fps   KB/s    skip  rung  encode       encodeUs  writeUs');
  for (const s of samples) {
    const cap = s.capKBps > 0 ? String(s.capKBps).padStart(9) : '  unlimit';
    const sz = `${s.width}x${s.height}`.padEnd(11);
    console.log(
      `${String(s.tMs).padStart(5)}  ${cap}  ${String(s.deliveredFps).padStart(4)}  ${String(s.kBps).padStart(6)}  ${String(s.skipped).padStart(4)}  ${String(s.rung).padStart(4)}  ${sz}  ${String(s.encodeUs).padStart(8)}  ${String(s.writeUs).padStart(7)}`
    );
  }
}

async function runBudgetTest() {
  // Use fixed rect= spec so GDI captures at steady target FPS even on a static desktop.
  const srv = await startStreamServer([
    '--input', 'screen:0:rect=0,0,1920,1080',
    '--fps', '15',
    '--mjpeg-quality', '85',
    '--bitrate-kbps', '800',
    '--scale-rung', '0',
  ]);
  try {
    // Wait briefly for first frame, then verify /status + /snapshot.jpg SOF consistency.
    await new Promise((r) => setTimeout(r, 400));
    const snap = await httpGet(`${srv.url}snapshot.jpg`);
    assert(snap.status === 200, `snapshot HTTP ${snap.status}`);
    const sof = parseJpegSof(snap.body);
    assert(sof && sof.width > 0 && sof.height > 0, 'snapshot valid JPEG SOF');

    const st0 = JSON.parse((await httpGet(`${srv.url}status`)).body.toString('utf8'));
    assert(st0.ok && st0.media.ok, 'status media ok');
    assert(st0.media.sourceWidth >= st0.media.encodeWidth, 'sourceWidth >= encodeWidth');
    assert(st0.media.encodeWidth === st0.media.width, 'encodeWidth == width');
    assert(st0.media.budgetKbps === 800, `budgetKbps expected 800 got ${st0.media.budgetKbps}`);
    console.log(`Snapshot SOF=${sof.width}x${sof.height}, status source=${st0.media.sourceWidth}x${st0.media.sourceHeight}, encode=${st0.media.encodeWidth}x${st0.media.encodeHeight}, rung=${st0.media.scaleRung}`);

    // Pull unthrottled for 5s under tight 800 kbps budget; rung should step down.
    const samples = await readMjpeg(`${srv.url}mjpeg`, () => 0, 5200);
    printTable('Tight budget (800 kbps, start rung 0)', samples);
    assert(samples.length >= 3, 'expected >= 3 sample windows');
    const stEnd = JSON.parse((await httpGet(`${srv.url}status`)).body.toString('utf8'));
    const snapEnd = await httpGet(`${srv.url}snapshot.jpg`);
    const sofEnd = parseJpegSof(snapEnd.body);
    assert(sofEnd.width === stEnd.media.encodeWidth && sofEnd.height === stEnd.media.encodeHeight,
      `final snapshot SOF ${sofEnd.width}x${sofEnd.height} != status ${stEnd.media.encodeWidth}x${stEnd.media.encodeHeight}`);
    assert(stEnd.media.scaleRung > 0, `expected rung > 0 under 800 kbps budget, got ${stEnd.media.scaleRung}`);
    assert(stEnd.media.encodeWidth < stEnd.media.sourceWidth, 'encodeWidth must shrink below sourceWidth');
    console.log(`PASS tight-budget: rung 0 -> ${stEnd.media.scaleRung}, ${stEnd.media.sourceWidth}x${stEnd.media.sourceHeight} -> ${stEnd.media.encodeWidth}x${stEnd.media.encodeHeight}, reason=${stEnd.media.scaleReason}`);
  } finally {
    await srv.stop();
  }
}

async function runThrottleRecoveryTest() {
  const srv = await startStreamServer([
    '--input', 'screen:0:rect=0,0,1920,1080',
    '--fps', '15',
    '--mjpeg-quality', '70',
    '--bitrate-kbps', '25000',
    '--scale-rung', '0',
  ]);
  try {
    const start = Date.now();
    // 0..2s unlimited, 2..7s throttled to 90 KB/s (720 kbps), 7..13s unlimited again.
    const getCap = () => {
      const elapsed = Date.now() - start;
      if (elapsed >= 2000 && elapsed < 7000) return 90 * 1024;
      return 0;
    };
    // Poll /status during the throttle so we observe the server's live rung
    // immediately (without waiting for the client's TCP receive buffer to drain).
    let serverRungDuringThrottle = -1;
    let serverReasonDuringThrottle = '';
    const pollTimer = setTimeout(async () => {
      try {
        const st = JSON.parse((await httpGet(`${srv.url}status`)).body.toString('utf8'));
        serverRungDuringThrottle = st.media?.scaleRung ?? -1;
        serverReasonDuringThrottle = st.media?.scaleReason ?? '';
      } catch {
        // ignored; asserted below
      }
    }, 6200);

    const samples = await readMjpeg(`${srv.url}mjpeg`, getCap, 13500);
    clearTimeout(pollTimer);
    printTable('Throttled TCP reader (unlimited -> 90 KB/s -> unlimited)', samples);

    const maxClientRung = Math.max(...samples.map((s) => s.rung));
    const peakRung = Math.max(maxClientRung, serverRungDuringThrottle);
    const afterRecovery = samples.filter((s) => s.tMs >= 11000);
    const endRung = afterRecovery.length ? afterRecovery[afterRecovery.length - 1].rung : -1;
    const endSkipped = afterRecovery.length ? afterRecovery[afterRecovery.length - 1].skipped : -1;

    assert(serverRungDuringThrottle >= 2,
      `expected server rung >= 2 during throttle, got ${serverRungDuringThrottle} (${serverReasonDuringThrottle})`);
    assert(peakRung >= 2, `expected throttle to push rung >= 2, got peakRung=${peakRung}`);
    assert(endRung >= 0 && endRung < peakRung, `expected recovery rung < ${peakRung}, got ${endRung}`);
    assert(endSkipped === 0, `expected 0 skipped frames after recovery, got ${endSkipped}`);
    console.log(`PASS throttle-recovery: rung 0 -> server=${serverRungDuringThrottle} (${serverReasonDuringThrottle}) / clientPeak=${maxClientRung} -> ${endRung} (recovered, skip=0)`);
  } finally {
    await srv.stop();
  }
}

async function main() {
  await runBudgetTest();
  await runThrottleRecoveryTest();
  console.log('\nok: test-stream-bandwidth');
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
