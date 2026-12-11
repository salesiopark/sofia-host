// RP2040 plugin for sofia-ide (main process): registers the rp2040 run-core host,
// USB connection detection, UF2 firmware flashing, starter template, examples, and docs.
'use strict';

const fs = require('fs');
const path = require('path');
const { execFile } = require('child_process');
const { rp2040Host, rp2040Layout, HOST_ROOT } = require('../core/hosts/rp2040.js');

function rp2040ProjectFiles(name) {
  return [
    ['config.sf', "const HOST = 'rp2040'\n"],
    ['main.sf', [
      'import rp2040 as rp',
      '',
      `print("${name} started on RP2040!")`,
      'while true do',
      '    rp.led(true)',
      '    rp.sleep(500)',
      '    rp.led(false)',
      '    rp.sleep(500)',
      'end',
      '',
    ].join('\n')],
  ];
}

function resolvePython(ctx) {
  const s = ctx && typeof ctx.settings === 'function' ? ctx.settings() : null;
  if (s && s.python) {
    return s.python;
  }
  if (process.env.SOFIA_PYTHON) {
    return process.env.SOFIA_PYTHON;
  }
  if (ctx && typeof ctx.bundled === 'function') {
    const b = ctx.bundled();
    const own = b ? path.join(b, 'python', 'python.exe') : '';
    if (process.platform === 'win32' && own && fs.existsSync(own)) {
      return own;
    }
  }
  if (ctx && ctx.core && typeof ctx.core.findPython === 'function') {
    const p = ctx.core.findPython();
    if (p) {
      return p;
    }
  }
  return process.platform === 'win32' ? 'python' : 'python3';
}

function runRp2040Tool(ctx, args, timeoutMs = 15000) {
  const py = resolvePython(ctx);
  const tool = path.join(HOST_ROOT, 'rp2040.py');
  return new Promise((resolve) => {
    if (!fs.existsSync(tool)) {
      resolve({ code: 1, stdout: '', stderr: `rp2040.py not found: ${tool}` });
      return;
    }
    const env = Object.assign({}, process.env, { PYTHONIOENCODING: 'utf-8', PYTHONUTF8: '1' });
    if (ctx && ctx.core && typeof ctx.core.resolveLayout === 'function' && typeof ctx.bundled === 'function') {
      const lay = ctx.core.resolveLayout(ctx.bundled());
      if (lay && lay.coreRoot) {
        env.SOFIA_SCRIPT_DIR = lay.coreRoot;
      }
    }
    execFile(py, ['-X', 'utf8', tool, ...args], { encoding: 'utf8', timeout: timeoutMs, env }, (err, stdout, stderr) => {
      resolve({
        code: err ? (typeof err.code === 'number' ? err.code : 1) : 0,
        stdout: stdout || '',
        stderr: stderr || (err ? err.message : ''),
      });
    });
  });
}

function createRp2040Plugin(ctx) {
  const { dialog } = ctx;

  async function checkStatus(preferredPort) {
    const args = ['--status', '--json'];
    if (preferredPort) {
      args.push('--port', String(preferredPort));
    }
    const r = await runRp2040Tool(ctx, args, 10000);
    try {
      return JSON.parse(r.stdout.trim());
    } catch (_) {
      return {
        status: 'disconnected',
        connected: false,
        uf2_ready: fs.existsSync(path.join(HOST_ROOT, 'build', 'sofia-rp2040.uf2')),
        uf2_path: path.join(HOST_ROOT, 'build', 'sofia-rp2040.uf2'),
        ports: [],
        bootsel_drives: [],
        message: r.stderr.trim() || 'RP2040 USB 상태 확인에 실패했습니다.',
      };
    }
  }

  async function flashUf2(opts = {}) {
    const args = ['--flash-uf2', '--json'];
    if (opts && opts.uf2Path) {
      args.push('--uf2', String(opts.uf2Path));
    }
    if (opts && opts.port) {
      args.push('--port', String(opts.port));
    }
    const r = await runRp2040Tool(ctx, args, 25000);
    try {
      return JSON.parse(r.stdout.trim());
    } catch (_) {
      return {
        ok: false,
        stage: 'error',
        message: r.stderr.trim() || '펌웨어 저장 중 알 수 없는 오류가 발생했습니다.',
      };
    }
  }

  async function pickUf2() {
    const r = await dialog.showOpenDialog(ctx.window(), {
      title: 'RP2040 펌웨어 파일(.uf2) 선택',
      defaultPath: path.join(HOST_ROOT, 'build'),
      properties: ['openFile'],
      filters: [{ name: 'RP2040 UF2 펌웨어 (*.uf2)', extensions: ['uf2'] }],
    });
    return r.canceled || !r.filePaths.length ? null : r.filePaths[0];
  }

  return {
    id: 'rp2040',
    hosts: [rp2040Host],
    hostNames: { rp2040: 'RP2040 보드' },
    web: {
      root: __dirname,
      scripts: ['rp2040-renderer.js'],
      styles: ['rp2040.css'],
    },
    ipc: {
      'rp:status': (e, port) => checkStatus(port),
      'rp:flashFirmware': (e, opts) => flashUf2(opts),
      'rp:pickFirmware': () => pickUf2(),
      'rp:stop': async (e, port) => {
        const args = ['--stop'];
        if (port) args.push('--port', String(port));
        const r = await runRp2040Tool(ctx, args, 8000);
        return { ok: r.code === 0, message: (r.stdout + r.stderr).trim() };
      },
      'rp:erase': async (e, port) => {
        const args = ['--erase'];
        if (port) args.push('--port', String(port));
        const r = await runRp2040Tool(ctx, args, 10000);
        return { ok: r.code === 0, message: (r.stdout + r.stderr).trim() };
      },
      'rp:bootsel': async (e, port) => {
        const args = ['--bootsel'];
        if (port) args.push('--port', String(port));
        const r = await runRp2040Tool(ctx, args, 8000);
        return { ok: r.code === 0, message: (r.stdout + r.stderr).trim() };
      },
      'rp:firmwareInfo': () => {
        const uf2 = path.join(HOST_ROOT, 'build', 'sofia-rp2040.uf2');
        if (!fs.existsSync(uf2)) {
          return { exists: false, path: uf2, size: 0 };
        }
        return { exists: true, path: uf2, size: fs.statSync(uf2).size };
      },
    },
    templates: { rp2040: rp2040ProjectFiles },
    examples: { rp2040: () => rp2040Layout({ root: ctx.sofiaRoot, coreRoot: ctx.bundled() }).rp2040Examples },
    libs: {},
    aiDocs: (docsRoot) => {
      const lay = rp2040Layout({ root: docsRoot, coreRoot: docsRoot });
      return fs.existsSync(lay.rp2040Spec) ? [lay.rp2040Spec] : [];
    },
    aiExamples: (docsRoot) => {
      const lay = rp2040Layout({ root: docsRoot, coreRoot: docsRoot });
      return fs.existsSync(lay.rp2040Examples) ? [{ label: 'RP2040 예제', dir: lay.rp2040Examples }] : [];
    },
  };
}

module.exports = { createRp2040Plugin, rp2040ProjectFiles };
