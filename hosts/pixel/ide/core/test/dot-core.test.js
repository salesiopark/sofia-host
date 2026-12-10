// Tests of the dot editor's core (app/dot-core.js):  node --test ide/core/test   (from sofia-host/hosts/pixel)
// The core is the port of the old editor, sofia-host/hosts/pixel/tests_data/dot-editor (Sofia; it was util/dot-editor). The first tests run the OLD Sofia code (paint.sf, picture.sf,
// export.sf and the colour functions of main.sf) with the real interpreter on the same input and compare: the points a
// tool paints, the state of a Picture after a long random series of operations with undo and redo, the exported
// modules (letter for letter) and the sheet. They are skipped when Python is not there.
'use strict';

const test = require('node:test');
const assert = require('node:assert');
const cp = require('child_process');
const fs = require('fs');
const os = require('os');
const path = require('path');
const D = require('../../app/dot-core.js');
const { decodePng } = require('../../app/png.js');

const { resolveLayout } = require('../hosts/pixel.js').registerPixel(require('./_sofia.js').fromCore('core/runcore.js'));   // (pixel's files are in the layout once its host is registered)
const SOFIA = require('./_sofia.js').SOFIA;
const LAY = resolveLayout(SOFIA);
const OLD = LAY.dotEditorFixture;
const RUN_PY = LAY.astRunPy;
const PYTHON = process.env.SOFIA_PYTHON || (process.platform === 'win32' ? 'python' : 'python3');
const OLD_OK = fs.existsSync(path.join(OLD, 'picture.sf')) && cp.spawnSync(PYTHON, ['--version']).status === 0;
if (process.env.SOFIA_REQUIRE_TOOLS === '1') {
  assert.ok(OLD_OK, `SOFIA_REQUIRE_TOOLS=1: missing dot-editor fixture (${OLD}) or python`);
}

function rng(seed) {
  let s = seed >>> 0;
  return () => {
    s = (Math.imul(s, 1664525) + 1013904223) >>> 0;
    return s / 4294967296;
  };
}

// ---------------------------------------------------------------- the old code, run

// the source of the colour functions of main.sf (main.sf itself is a program: only these are taken)
function oldColorFunctions() {
  const lines = fs.readFileSync(path.join(OLD, 'main.sf'), 'utf8').split('\n');
  const out = [];
  for (const name of ['hexOf', 'toHsl', 'fromHsl', 'shadesOf']) {
    const i = lines.findIndex((l) => l.startsWith(`func ${name}(`));
    assert.ok(i >= 0, `main.sf has no func ${name}`);
    if (/ end\s*$/.test(lines[i])) {
      out.push(lines[i]);
      continue;
    }
    let j = i;
    while (lines[j].trimEnd() !== 'end') {
      j += 1;
    }
    out.push(...lines.slice(i, j + 1));
  }
  return out.join('\n');
}

const DRIVER = `import json
import file
import paint
import picture
import export

const SHADE_TOP = 0.94
const SHADE_BOTTOM = 0.08

${'__COLOR__'}

func snap(pic)
    let frames = {}
    for k = 0, pic.count() - 1 do frames:push(pic.rows(k)) end
    let anims = {}
    for a in pic.anims do anims:push({name = a.name, frames = a.frames, time = a.time, loops = a.loops}) end
    return {w = pic.w, h = pic.h, cur = pic.cur, columns = pic.columns, frames = frames, anims = anims,
        dirty = pic.isDirty(), canUndo = pic.canUndo(), canRedo = pic.canRedo()}
end

func runOps(ops)
    let pic = nil
    let out = {}
    for op in ops do
        let k = op[0]
        let extra = nil
        if k == 'init' then
            pic = picture.Picture(op[1], op[2])
        elseif k == 'stroke' then
            pic.begin()
            for p in op[1] do pic.set(p[0], p[1], p[2]) end
            extra = pic.commit()
        elseif k == 'fill' then
            let pts = paint.area(pic, op[1], op[2])
            pic.begin()
            for p in pts do pic.set(p[0], p[1], op[3]) end
            extra = {pts, pic.commit()}
        elseif k == 'flipX' then
            pic.flipX(op[1])
        elseif k == 'flipY' then
            pic.flipY(op[1])
        elseif k == 'shift' then
            pic.shift(op[1], op[2], op[3])
        elseif k == 'clear' then
            pic.clearAll(op[1])
        elseif k == 'turn' then
            pic.turn()
        elseif k == 'resize' then
            pic.resize(op[1], op[2])
        elseif k == 'addFrame' then
            extra = pic.addFrame(op[1])
        elseif k == 'deleteFrame' then
            extra = pic.deleteFrame()
        elseif k == 'moveFrame' then
            extra = pic.moveFrame(op[1])
        elseif k == 'select' then
            pic.select(op[1])
        elseif k == 'setAnims' then
            pic.setAnims(op[1])
        elseif k == 'undo' then
            extra = pic.undo()
        elseif k == 'redo' then
            extra = pic.redo()
        elseif k == 'markSaved' then
            pic.markSaved()
        elseif k == 'markDirty' then
            pic.markDirty()
        elseif k == 'columns' then
            pic.columns = op[1]
        elseif k == 'export' then
            extra = {sf = export.sfCode(pic, 'hero'), sprite = export.spriteCode(pic, 'hero'), sheet = export.sheetBytes(pic),
                colors = pic.colors(), data = picture.toData(pic)}
        end
        let entry = {=}
        entry.snap = snap(pic)
        if extra ~= nil then entry.extra = extra end
        out:push(entry)
    end
    return out
end

func runPaint(cases)
    let out = {}
    for c in cases do
        let k = c[0]
        if k == 'line' then
            out:push(paint.line(c[1], c[2], c[3], c[4]))
        elseif k == 'rect' then
            out:push(paint.rect(c[1], c[2], c[3], c[4], c[5]))
        elseif k == 'ellipse' then
            out:push(paint.ellipse(c[1], c[2], c[3], c[4], c[5]))
        elseif k == 'square' then
            out:push(paint.square(c[1], c[2], c[3], c[4]))
        elseif k == 'straight' then
            out:push(paint.straight(c[1], c[2], c[3], c[4]))
        elseif k == 'mirror' then
            out:push(paint.mirror(c[1], c[2], c[3], c[4]))
        end
    end
    return out
end

func runColors(items)
    let out = {}
    for c in items do
        let h, s, l = toHsl(c)
        out:push({hsl = {h, s, l}, shades = shadesOf(c, 16)})
    end
    return out
end

func runFromData(items)
    let out = {}
    for d in items do
        let ok, r = pcall(func() return picture.fromData(d) end)
        out:push({ok = ok, r = r})
    end
    return out
end

let job = json.decode(file.read('job.json'))
let result = {=}
result.ops = {}
for ops in job.ops do result.ops:push(runOps(ops)) end
result.paint = runPaint(job.paint)
result.colors = runColors(job.colors)
result.fromData = runFromData(job.fromData)
file.write('result.json', json.encode(result))
print('done')
`;

// runs the old code on the job; → the result (parsed JSON)
function runOld(job) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'sofia-dotold-'));
  try {
    for (const f of ['picture.sf', 'paint.sf', 'export.sf']) {
      fs.copyFileSync(path.join(OLD, f), path.join(dir, f));
    }
    fs.writeFileSync(path.join(dir, 'main.sf'), DRIVER.replace('__COLOR__', oldColorFunctions()), 'utf8');
    fs.writeFileSync(path.join(dir, 'job.json'), JSON.stringify(job), 'utf8');
    const r = cp.spawnSync(PYTHON, ['-X', 'utf8', RUN_PY, path.join(dir, 'main.sf')], {
      cwd: dir, encoding: 'utf8', timeout: 600000, maxBuffer: 1 << 26, env: Object.assign({}, process.env, { PYTHONIOENCODING: 'utf-8' }),
    });
    assert.ok(fs.existsSync(path.join(dir, 'result.json')), `the old code did not finish: ${r.stderr || r.stdout}`);
    return JSON.parse(fs.readFileSync(path.join(dir, 'result.json'), 'utf8'));
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
}

// ---------------------------------------------------------------- the same operations in JS

function snapJs(pic) {
  return {
    w: pic.w, h: pic.h, cur: pic.cur, columns: pic.columns,
    frames: pic.frames.map((_, k) => pic.rows(k)),
    anims: pic.anims.map((a) => ({ name: a.name, frames: a.frames.slice(), time: a.time, loops: a.loops })),
    dirty: pic.isDirty(), canUndo: pic.canUndo(), canRedo: pic.canRedo(),
  };
}

function runOpsJs(ops) {
  let pic = null;
  const out = [];
  for (const op of ops) {
    let extra = null;
    switch (op[0]) {
      case 'init': pic = new D.Picture(op[1], op[2]); break;
      case 'stroke':
        pic.begin();
        for (const p of op[1]) {
          pic.set(p[0], p[1], p[2]);
        }
        extra = pic.commit();
        break;
      case 'fill': {
        const pts = D.area(pic, op[1], op[2]);
        pic.begin();
        for (const p of pts) {
          pic.set(p[0], p[1], op[3]);
        }
        extra = [pts, pic.commit()];
        break;
      }
      case 'flipX': pic.flipX(op[1]); break;
      case 'flipY': pic.flipY(op[1]); break;
      case 'shift': pic.shift(op[1], op[2], op[3]); break;
      case 'clear': pic.clearAll(op[1]); break;
      case 'turn': pic.turn(); break;
      case 'resize': pic.resize(op[1], op[2]); break;
      case 'addFrame': extra = pic.addFrame(op[1]); break;
      case 'deleteFrame': extra = pic.deleteFrame(); break;
      case 'moveFrame': extra = pic.moveFrame(op[1]); break;
      case 'select': pic.select(op[1]); break;
      case 'setAnims': pic.setAnims(op[1]); break;
      case 'undo': extra = pic.undo(); break;
      case 'redo': extra = pic.redo(); break;
      case 'markSaved': pic.markSaved(); break;
      case 'markDirty': pic.markDirty(); break;
      case 'columns': pic.columns = op[1]; break;
      case 'export':
        extra = {
          sf: D.sfCode(pic, 'hero', { legacy: true }), sprite: D.spriteCode(pic, 'hero', { legacy: true }),
          sheet: D.sheetRgba(pic), colors: pic.colors(), data: D.toData(pic),
        };
        break;
      default: throw new Error(`unknown op ${op[0]}`);
    }
    out.push({ snap: snapJs(pic), extra });
  }
  return out;
}

// ---------------------------------------------------------------- the random input

const COLORS = ['#ff0000', '#00ff00', '#0000ff', '#ffffff', '#102030', null];

// a series of operations on a small picture (the generator follows the size and the frame count so that every
// operation has valid arguments)
function randomOps(seed, steps) {
  const r = rng(seed);
  const pick = (a) => a[Math.floor(r() * a.length)];
  const int = (lo, hi) => lo + Math.floor(r() * (hi - lo + 1));
  let w = int(2, 9);
  let h = int(2, 9);
  let n = 1;
  const ops = [['init', w, h]];
  for (let i = 0; i < steps; i++) {
    const roll = r();
    if (roll < 0.30) {
      const pts = [];
      const c = pick(COLORS);
      for (let k = int(1, 12); k > 0; k--) {
        pts.push([int(-1, w), int(-1, h), r() < 0.8 ? c : pick(COLORS)]);
      }
      ops.push(['stroke', pts]);
    } else if (roll < 0.38) {
      ops.push(['fill', int(-1, w), int(-1, h), pick(COLORS)]);
    } else if (roll < 0.43) {
      ops.push([pick(['flipX', 'flipY']), r() < 0.5]);
    } else if (roll < 0.47) {
      ops.push(['shift', int(-w, w), int(-h, h), r() < 0.5]);
    } else if (roll < 0.50) {
      ops.push(['clear', r() < 0.5]);
    } else if (roll < 0.53) {
      ops.push(['turn']);
      [w, h] = [h, w];
    } else if (roll < 0.57) {
      w = int(1, 9);
      h = int(1, 9);
      ops.push(['resize', w, h]);
    } else if (roll < 0.63) {
      ops.push(['addFrame', r() < 0.5]);
      n += 1;
    } else if (roll < 0.66) {
      ops.push(['deleteFrame']);
      n = Math.max(1, n - 1);
    } else if (roll < 0.70) {
      ops.push(['moveFrame', pick([-1, 1])]);
    } else if (roll < 0.74) {
      ops.push(['select', int(0, n - 1)]);
    } else if (roll < 0.78) {
      const anims = [];
      for (const name of ['idle', 'walk', 'run'].slice(0, int(0, 3))) {
        const frames = [];
        for (let k = int(1, 5); k > 0; k--) {
          frames.push(int(0, n - 1));
        }
        anims.push({ name, frames, time: pick([0.1, 0.15, 0.3, 0.5]), loops: int(0, 3) });
      }
      ops.push(['setAnims', anims]);
    } else if (roll < 0.90) {
      ops.push([pick(['undo', 'undo', 'redo'])]);
    } else if (roll < 0.93) {
      ops.push([pick(['markSaved', 'markDirty'])]);
    } else if (roll < 0.95) {
      ops.push(['columns', int(0, 4)]);
    } else {
      ops.push(['export']);
    }
  }
  ops.push(['export']);
  return ops;
}

function randomPaint(seed, count) {
  const r = rng(seed);
  const int = (lo, hi) => lo + Math.floor(r() * (hi - lo + 1));
  const cases = [];
  for (let i = 0; i < count; i++) {
    const a = [int(-4, 20), int(-4, 20), int(-4, 20), int(-4, 20)];
    if (r() < 0.15) {
      a[2] = a[0];                           // flat ones
    }
    if (r() < 0.15) {
      a[3] = a[1];
    }
    const kind = ['line', 'rect', 'ellipse', 'ellipse', 'square', 'straight'][int(0, 5)];
    cases.push(kind === 'rect' || kind === 'ellipse' ? [kind, ...a, r() < 0.5] : [kind, ...a]);
  }
  for (let i = 0; i < 30; i++) {
    const pts = [];
    for (let k = int(1, 6); k > 0; k--) {
      pts.push([int(0, 11), int(0, 9)]);
    }
    cases.push(['mirror', pts, 12, 10, int(0, 3)]);
  }
  return cases;
}

function randomColors(seed, count) {
  const r = rng(seed);
  const out = D.PALETTE.slice();
  out.push('#000000', '#ffffff', '#808080', '#fefefe', '#010101');
  for (let i = 0; i < count; i++) {
    out.push(D.hexOf(Math.floor(r() * 256), Math.floor(r() * 256), Math.floor(r() * 256)));
  }
  return out;
}

const BAD_DATA = [
  null, 3, {}, { version: 3 }, { version: 1 }, { version: 1, w: 0, h: 2, rows: [] }, { version: 1, w: 129, h: 2, rows: [] },
  { version: 1, w: 2, h: 2, rows: [[null, null]] }, { version: 1, w: 2, h: 2, rows: [[null, null], [null]] },
  { version: 1, w: 2, h: 1, rows: [[null, '#12345g']] }, { version: 1, w: 2, h: 1, rows: [[null, 5]] },
  { version: 1, w: 2, h: 1, rows: [['#ABCDEF', null]] },
  { version: 2, w: 2, h: 1, frames: [] }, { version: 2, w: 2, h: 1, frames: 7 },
  { version: 2, w: 1, h: 1, frames: [[[null]], [['#000000']]] },
  { version: 2, w: 1, h: 1, frames: [[[null]], [['#000000']]], columns: 2 },
  { version: 2, w: 1, h: 1, frames: [[[null]]], columns: 99 },
  { version: 2, w: 1, h: 1, frames: [[[null]], [[null]]], anims: [{ name: 'walk', frames: [0, 1], time: 0.3, loops: 0 }] },
  { version: 2, w: 1, h: 1, frames: [[[null]]], anims: [{ name: 'Walk', frames: [0], time: 0.3 }] },
  { version: 2, w: 1, h: 1, frames: [[[null]]], anims: [{ name: 'a', frames: [0], time: 0.3 }, { name: 'a', frames: [0], time: 0.3 }] },
  { version: 2, w: 1, h: 1, frames: [[[null]]], anims: [{ name: 'a', frames: [1], time: 0.3 }] },
  { version: 2, w: 1, h: 1, frames: [[[null]]], anims: [{ name: 'a', frames: [], time: 0.3 }] },
  { version: 2, w: 1, h: 1, frames: [[[null]]], anims: [{ name: 'a', frames: [0], time: 0 }] },
  { version: 2, w: 1, h: 1, frames: [[[null]]], anims: [{ name: 'a', frames: [0], time: 61 }] },
  { version: 2, w: 1, h: 1, frames: [[[null]]], anims: [{ name: 'a', frames: [0], time: 1, loops: 1.5 }] },
  { version: 2, w: 1, h: 1, frames: [[[null]]], anims: 'x' },
];

let OLD_RESULT = null;
function oldResult() {
  if (!OLD_RESULT) {
    const ops = [];
    for (let s = 1; s <= 40; s++) {
      ops.push(randomOps(s, 60));
    }
    OLD_RESULT = {
      ops,
      paintCases: randomPaint(7, 300),
      colors: randomColors(5, 200),
      result: null,
    };
    OLD_RESULT.result = runOld({ ops, paint: OLD_RESULT.paintCases, colors: OLD_RESULT.colors, fromData: BAD_DATA });
  }
  return OLD_RESULT;
}

// ---------------------------------------------------------------- the tests

test('paint: the points of line, rect, ellipse, square, straight and mirror are the old ones', { skip: !OLD_OK }, () => {
  const { paintCases, result } = oldResult();
  paintCases.forEach((c, i) => {
    const [kind, ...a] = c;
    const mine = kind === 'line' ? D.line(...a) : kind === 'rect' ? D.rect(...a) : kind === 'ellipse' ? D.ellipse(...a)
      : kind === 'square' ? D.square(...a) : kind === 'straight' ? D.straight(...a) : D.mirror(...a);
    assert.deepStrictEqual(mine, result.paint[i], `case ${i}: ${JSON.stringify(c)}`);
  });
});

test('Picture: 40 random series of operations (undo, redo, frames, animations) end the same at every step', { skip: !OLD_OK }, () => {
  const { ops, result } = oldResult();
  ops.forEach((series, s) => {
    const mine = runOpsJs(series);
    assert.strictEqual(mine.length, result.ops[s].length);
    mine.forEach((m, i) => {
      const old = result.ops[s][i];
      if (old.extra === undefined) {
        old.extra = null;                       // (the old driver leaves the key out: a dict cannot hold nil)
      }
      assert.deepStrictEqual(m.snap, old.snap, `series ${s + 1} step ${i} ${JSON.stringify(series[i]).slice(0, 120)}`);
      if (series[i][0] === 'export') {
        assert.strictEqual(m.extra.sf, old.extra.sf, `series ${s + 1} step ${i}: sfCode`);
        assert.strictEqual(m.extra.sprite, old.extra.sprite, `series ${s + 1} step ${i}: spriteCode`);
        assert.deepStrictEqual(m.extra.colors, old.extra.colors, 'colors');
        assert.deepStrictEqual(m.extra.data, old.extra.data, `series ${s + 1} step ${i}: toData`);
        const sheet = m.extra.sheet;
        const png = decodePng(Buffer.from(old.extra.sheet));
        assert.strictEqual(sheet.w, png.w, `series ${s + 1} step ${i}: sheet width`);
        assert.strictEqual(sheet.h, png.h);
        assert.ok(Buffer.from(sheet.rgba).equals(png.rgba), `series ${s + 1} step ${i}: the sheet's points`);
      } else {
        assert.deepStrictEqual(m.extra, old.extra, `series ${s + 1} step ${i}: result of ${series[i][0]}`);
      }
    });
  });
});

test('colours: HSL, and the 16 steps of lightness of a colour, are the old ones', { skip: !OLD_OK }, () => {
  const { colors, result } = oldResult();
  colors.forEach((c, i) => {
    const hsl = D.toHsl(c);
    hsl.forEach((v, k) => assert.ok(Math.abs(v - result.colors[i].hsl[k]) < 1e-12, `${c} hsl[${k}]: ${v} vs ${result.colors[i].hsl[k]}`));
    assert.deepStrictEqual(D.shadesOf(c, 16), result.colors[i].shades, `shades of ${c}`);
  });
});

test('fromData: the old works JSON is read, and every wrong one is refused with the old words', { skip: !OLD_OK }, () => {
  const { result } = oldResult();
  BAD_DATA.forEach((d, i) => {
    const old = result.fromData[i];
    let mine;
    try {
      mine = { ok: true, r: D.fromData(d) };
    } catch (e) {
      mine = { ok: false, r: e.message };
    }
    assert.strictEqual(mine.ok, old.ok, `case ${i} ${JSON.stringify(d)}: ${mine.r && mine.r.message || JSON.stringify(mine.r)} / ${JSON.stringify(old.r)}`);
    if (old.ok) {
      assert.deepStrictEqual(mine.r, old.r, `case ${i}`);
    } else {
      assert.strictEqual(mine.r, old.r, `case ${i}`);
    }
  });
});

// ---------------------------------------------------------------- what is new

test('palette: 64 colours, 16 a row, all different', () => {
  assert.strictEqual(D.PALETTE.length, 64);
  assert.ok(D.PALETTE.every(D.isColor));
  assert.strictEqual(new Set(D.PALETTE).size, 64);
  assert.strictEqual(D.PAL_COLS, 16);
});

test('Picture: a stroke is one record; set outside a stroke is refused; undo back to saved is not dirty', () => {
  const p = new D.Picture(4, 3);
  assert.throws(() => p.set(0, 0, '#ffffff'), /between begin/);
  p.begin();
  p.set(0, 0, '#ffffff');
  p.set(1, 0, '#ffffff');
  p.set(0, 0, '#000000');
  p.set(9, 9, '#000000');                      // outside: nothing
  assert.strictEqual(p.commit(), 2);
  assert.strictEqual(p.canUndo(), true);
  assert.strictEqual(p.isDirty(), true);
  p.markSaved();
  assert.strictEqual(p.isDirty(), false);
  p.begin();
  p.set(2, 2, '#ff0000');
  p.commit();
  assert.strictEqual(p.isDirty(), true);
  p.undo();
  assert.strictEqual(p.isDirty(), false);
  p.begin();
  p.set(0, 0, '#000000');                      // no change: no record
  assert.strictEqual(p.commit(), 0);
  p.undo();
  assert.strictEqual(p.get(0, 0), null);
  assert.strictEqual(p.isDirty(), true);
});

test('Picture: the undo records keep to 200 and to 2 million points', () => {
  const p = new D.Picture(2, 2);
  for (let i = 0; i < 250; i++) {
    p.begin();
    p.set(0, 0, i % 2 ? '#ffffff' : '#000000');
    p.commit();
  }
  let n = 0;
  while (p.undo()) {
    n += 1;
  }
  assert.strictEqual(n, 200);
  const big = new D.Picture(128, 128);
  for (let k = 0; k < 40; k++) {
    big.addFrame(true);
  }
  for (let i = 0; i < 100; i++) {
    big.flipX(true);
  }
  let m = 0;
  while (big.undo()) {
    m += 1;
  }
  assert.ok(m < 100 && m >= 1, `${m} records of a whole-document change kept`);
});

test('sheet: columns, the cells left over, frames back from the RGBA', () => {
  const p = new D.Picture(3, 2);
  p.addFrame(false);
  p.addFrame(false);
  p.begin();
  p.set(1, 1, '#123456');
  p.commit();
  p.select(0);
  p.begin();
  p.set(0, 0, '#abcdef');
  p.commit();
  p.columns = 2;                              // 3 frames in 2 columns: 6 × 4, the 4th cell stays transparent
  const s = D.sheetRgba(p);
  assert.deepStrictEqual([s.w, s.h, s.cols, s.rows], [6, 4, 2, 2]);
  assert.strictEqual(s.rgba[3], 255);
  assert.strictEqual(s.rgba[((2 * 6 + 3) * 4) + 3], 0);
  const back = D.framesFromRgba(s, { fw: 3, fh: 2, n: 3 });
  assert.strictEqual(back.frames.length, 3);
  assert.deepStrictEqual(back.frames, p.frames);
  assert.strictEqual(back.columns, 2);
  assert.strictEqual(back.partial, 0);
  const wide = new D.Picture(100, 4);          // the host's 2048-point limit: 20 frames fit in a row
  for (let i = 0; i < 29; i++) {
    wide.addFrame(false);
  }
  assert.strictEqual(D.sheetColumns(wide), 20);
  wide.columns = 30;
  assert.strictEqual(D.sheetColumns(wide), 20);
});

test('framesFromRgba: alpha under 128 is transparent, from 128 opaque, and the changed ones are counted', () => {
  const rgba = new Uint8Array([
    10, 20, 30, 255, 40, 50, 60, 0, 70, 80, 90, 127, 100, 110, 120, 128,
  ]);
  const r = D.framesFromRgba({ w: 4, h: 1, rgba });
  assert.deepStrictEqual(r.frames[0], ['#0a141e', null, null, '#646e78']);
  assert.strictEqual(r.partial, 2);
  assert.throws(() => D.framesFromRgba({ w: 4, h: 1, rgba }, { fw: 3, fh: 1 }), /나누어떨어지지/);
  assert.throws(() => D.framesFromRgba({ w: 4, h: 1, rgba }, { fw: 129, fh: 1 }), /128점/);
});

test('meta: the PNG chunk round trips and a chunk that does not fit is ignored', () => {
  const p = new D.Picture(8, 8);
  p.addFrame(false);
  p.addFrame(false);
  p.setAnims([{ name: 'walk', frames: [0, 1, 2, 1], time: 0.4, loops: 0 }, { name: 'hit', frames: [2], time: 0.1, loops: 1 }]);
  const text = D.metaOf(p);
  assert.match(text, /^[\x20-\x7e]*$/);
  const s = D.sheetRgba(p);
  const m = D.parseMeta(text, s.w, s.h);
  assert.deepStrictEqual([m.fw, m.fh, m.n, m.cols], [8, 8, 3, 3]);
  assert.deepStrictEqual(m.anims, p.anims);
  assert.strictEqual(D.parseMeta(text, s.w + 1, s.h), null);          // the sheet is not that size
  assert.strictEqual(D.parseMeta('not json', 24, 8), null);
  assert.strictEqual(D.parseMeta('{"v":2}', 24, 8), null);
  assert.strictEqual(D.parseMeta(text.replace('"n":3', '"n":9'), 24, 8), null);
  assert.strictEqual(D.parseMeta(text.replace('[0,1,2,1]', '[0,1,5,1]'), 24, 8), null);
});

test('guessFrame, sheetProblem', () => {
  assert.deepStrictEqual(D.guessFrame(64, 16), { w: 16, h: 16 });
  assert.deepStrictEqual(D.guessFrame(16, 64), { w: 16, h: 16 });
  assert.strictEqual(D.guessFrame(16, 16), null);
  assert.strictEqual(D.guessFrame(40, 24), null);
  assert.deepStrictEqual(D.guessFrame(256, 128), { w: 128, h: 128 });
  assert.deepStrictEqual(D.guessFrame(1000, 700), { w: 128, h: 128 });
  assert.strictEqual(D.sheetProblem(64, 16, 16, 16), null);
  assert.match(D.sheetProblem(64, 16, 24, 16), /나누어떨어지지/);
  assert.match(D.sheetProblem(2048, 2048, 8, 8), /64프레임/);
  assert.match(D.sheetProblem(64, 16, 0, 16), /1 이상/);
});

test('names: a module name from a file name', () => {
  assert.strictEqual(D.moduleNameOf('hero.png'), 'hero');
  assert.strictEqual(D.moduleNameOf('Hero_1.png'), null);
  assert.strictEqual(D.moduleNameOf('big_star.PNG'), 'big_star');
  assert.strictEqual(D.moduleNameOf('main.png'), null);
  assert.strictEqual(D.moduleNameOf('con.png'), null);
  assert.strictEqual(D.suggestName('Hero_1.png'), 'hero_1');
  assert.strictEqual(D.suggestName('1up.png'), 'img1up');
  assert.strictEqual(D.suggestName('main.png'), 'main1');
  assert.strictEqual(D.suggestName('a'.repeat(40) + '.png').length, 24);
  assert.match(D.nameProblem('Abc'), /영문 소문자/);
  assert.strictEqual(D.nameProblem('abc_1'), null);
});

test('exported modules: the new header says where to edit, and the first line is the one the editor knows', () => {
  const p = new D.Picture(2, 2);
  p.begin();
  p.set(0, 0, '#112233');
  p.commit();
  const sf = D.sfCode(p, 'dot');
  assert.ok(sf.startsWith(D.HEADER));
  assert.match(sf, /IDE에서 dot\.png를 열어/);
  assert.ok(!/works/.test(sf));
  p.addFrame(false);
  assert.ok(D.moduleCode(p, 'dot').includes('func sprite()'));
  assert.ok(D.spriteCode(p, 'dot').startsWith(D.HEADER));
  assert.ok(D.moduleCode(new D.Picture(2, 2), 'dot').includes('func make()'));
});
