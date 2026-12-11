// RP2040 run-core host descriptor (matches sofia-ide's registerHost contract).
'use strict';

const fs = require('fs');
const path = require('path');

const HOST_ROOT = path.resolve(__dirname, '..', '..', '..');
const HOST_IN_ASAR = /\.asar([\\/]|$)/i.test(HOST_ROOT);
const HOST_HAS_TOOL = !HOST_IN_ASAR && fs.existsSync(path.join(HOST_ROOT, 'rp2040.py'));

function rp2040Layout({ root, coreRoot }) {
  const rp2040Root = HOST_HAS_TOOL ? HOST_ROOT : path.join(coreRoot, 'hosts', 'rp2040');
  return {
    rp2040Root,
    rp2040Py: path.join(rp2040Root, 'rp2040.py'),
    rp2040Hostlist: path.join(rp2040Root, 'hostlist.txt'),
    rp2040Uf2: path.join(rp2040Root, 'build', 'sofia-rp2040.uf2'),
    rp2040Examples: path.join(rp2040Root, 'examples'),
    rp2040Spec: path.join(rp2040Root, 'docs', 'rp2040모듈-명세.md'),
  };
}

const TOOL_CANDIDATES = [['hosts', 'rp2040', 'rp2040.py']];

const rp2040Host = {
  id: 'rp2040',
  exe: 'rp2040',
  toolCandidates: TOOL_CANDIDATES,
  toolPaths: HOST_HAS_TOOL ? [path.join(HOST_ROOT, 'rp2040.py')] : [],
  tool: TOOL_CANDIDATES[0],
  importRe: /^import\s+rp2040\b/m,
  confRe: /^\s*const\s+HOST\s*=\s*\(*\s*(?:'rp2040'|"rp2040")/m,
  missingRe: /module 'rp2040' not found/,
  layout: rp2040Layout,
};

function registerRp2040(core) {
  core.registerHost(rp2040Host);
  return core;
}

module.exports = { rp2040Host, rp2040Layout, registerRp2040, HOST_ROOT };
