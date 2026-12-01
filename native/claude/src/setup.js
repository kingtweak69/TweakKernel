// claude setup, the part Node.js does (run by the claude launcher once
// node.exe is in place): fetches Claude Code and busybox-w32 from where
// their authors publish them, and the settings Claude Code needs to start
// without its first-run screens. Run again to repair; files already in
// place are kept.
'use strict';
const fs = require('fs');
const https = require('https');
const path = require('path');
const zlib = require('zlib');

const CC_VERSION = '2.1.112'; // the last release that is a Node.js script
const CC_URL = `https://registry.npmjs.org/@anthropic-ai/claude-code/-/claude-code-${CC_VERSION}.tgz`;
const BUSYBOX_URL = 'https://frippery.org/files/busybox/busybox64.exe';
const CC = 'C:\\Users\\cc';
const HOME = 'C:\\Users\\TweakUser';

function get(url, hops = 0) {
  return new Promise((resolve, reject) => {
    https.get(url, (res) => {
      if (res.statusCode >= 300 && res.statusCode < 400 && res.headers.location && hops < 6) {
        res.resume();
        resolve(get(new URL(res.headers.location, url).toString(), hops + 1));
        return;
      }
      if (res.statusCode !== 200) {
        res.resume();
        reject(new Error(`${url}: HTTP ${res.statusCode}`));
        return;
      }
      const parts = [];
      let n = 0, shown = 0;
      const total = Number(res.headers['content-length'] || 0);
      res.on('data', (c) => {
        parts.push(c);
        n += c.length;
        if (n - shown >= 4 << 20) {
          shown = n;
          process.stdout.write(`  ${(n / 1048576).toFixed(0)} MiB${total ? ` of ${(total / 1048576).toFixed(0)}` : ''}\r\n`);
        }
      });
      res.on('end', () => resolve(Buffer.concat(parts)));
      res.on('error', reject);
    }).on('error', reject);
  });
}

// The npm package: a gzip'd tar with everything under package/. Other
// platforms' ripgrep builds are left out.
function untar(buf, dest) {
  let off = 0, files = 0, longName = null;
  while (off + 512 <= buf.length) {
    const h = buf.subarray(off, off + 512);
    if (h.every((b) => b === 0)) break;
    const str = (a, b) => h.subarray(a, b).toString('utf8').replace(/\0.*$/s, '');
    let name = str(0, 100);
    const prefix = str(345, 500);
    if (prefix) name = prefix + '/' + name;
    const size = parseInt(str(124, 136).trim() || '0', 8);
    const type = String.fromCharCode(h[156] || 48);
    const body = buf.subarray(off + 512, off + 512 + size);
    off += 512 + Math.ceil(size / 512) * 512;
    if (type === 'L') { longName = body.toString('utf8').replace(/\0.*$/s, ''); continue; }
    if (longName) { name = longName; longName = null; }
    if (type !== '0' && type !== '\0') continue;
    const rel = name.replace(/^package\//, '');
    if (rel.includes('..')) continue;
    const m = rel.match(/^vendor\/ripgrep\/([^/]+)\//);
    if (m && m[1] !== 'x64-win32') continue;
    const out = path.join(dest, ...rel.split('/'));
    fs.mkdirSync(path.dirname(out), { recursive: true });
    fs.writeFileSync(out, body);
    files++;
  }
  return files;
}

function have(p) {
  try { return fs.statSync(p).size > 0; } catch { return false; }
}

async function main() {
  for (const d of [CC, HOME, 'C:\\tmp']) fs.mkdirSync(d, { recursive: true });

  if (have(path.join(CC, 'cli.js'))) {
    console.log(`Claude Code: already in ${CC}`);
  } else {
    console.log(`Claude Code ${CC_VERSION}: downloading from registry.npmjs.org`);
    const tgz = await get(CC_URL);
    const n = untar(zlib.gunzipSync(tgz), CC);
    console.log(`Claude Code: ${n} files in ${CC}`);
  }

  const bash = path.join(CC, 'bash.exe');
  if (have(bash)) {
    console.log(`busybox-w32: already ${bash}`);
  } else {
    console.log('busybox-w32 (the shell for Claude Code\'s Bash tool): downloading from frippery.org');
    fs.writeFileSync(bash, await get(BUSYBOX_URL));
    console.log(`busybox-w32: ${bash}`);
  }

  // Skip the first-run screens (theme, login method): the login is the
  // token in tweakwin.env.
  const cfg = path.join(HOME, '.claude.json');
  let j = {};
  try { j = JSON.parse(fs.readFileSync(cfg, 'utf8')); } catch {}
  if (!j.hasCompletedOnboarding) {
    j.hasCompletedOnboarding = true;
    if (!j.theme) j.theme = 'dark';
    fs.writeFileSync(cfg, JSON.stringify(j, null, 2));
    console.log(`settings: ${cfg}`);
  }
}

main().then(() => process.exit(0), (e) => {
  console.error(`claude setup: ${e.message}`);
  process.exit(1);
});
