// SPDX-License-Identifier: MIT
// Fails when the site's data disagree with each other or with the repository,
// when a built image is over its size budget, or when a chart color loses its
// contrast. Run after the build: node scripts/check-data.mjs dist
// site/README.md lists every source and what each check guards.
import fs from 'node:fs';
import path from 'node:path';
import { REPO_ROOT } from '../src/lib/paths.mjs';

const DIST = path.resolve(process.argv[2] ?? 'dist');
const errors = [];
const fail = (msg) => errors.push(msg);
const read = (rel) => fs.readFileSync(path.join(REPO_ROOT, rel), 'utf8');
const json = (rel) => JSON.parse(read(rel));

// A Markdown table under a heading of README.md, as rows of cells, header first.
function tableUnder(text, heading) {
	const lines = text.split('\n');
	const at = lines.findIndex((l) => /^#{1,4}\s/.test(l) && l.replace(/^#+\s*/, '').trim() === heading);
	if (at < 0) return fail(`README.md: no "${heading}" heading`), [];
	const rows = [];
	for (let i = at + 1; i < lines.length; i++) {
		const l = lines[i];
		if (/^#{1,4}\s/.test(l)) break;
		if (!l.startsWith('|')) {
			if (rows.length) break;
			continue;
		}
		const cells = l.replace(/^\||\|$/g, '').split(/(?<!\\)\|/).map((c) => c.trim());
		if (!cells.every((c) => /^:?-+:?$/.test(c))) rows.push(cells);
	}
	return rows;
}

const readme = read('README.md');
const cores = json('docs/data/cores.json');
const tierOf = new Map(cores.cores.map((c) => [c.name, c.tier]));
const coreName = (cell) => cell.replace(/\s*\(5XT\)\s*$/, '').trim();

// 1. README's status words agree with cores.json's tiers.
const WORDS = { supported: 'supported', works: 'supported', experimental: 'experimental', 'in bring-up': 'bring-up', 'bring-up': 'bring-up', 'not started': 'wanted' };
const [, ...works] = tableUnder(readme, 'What works');
for (const [gpu, , status = ''] of works) {
	const word = /\*\*([^*]+?)[.:,]?\*\*/.exec(status)?.[1].toLowerCase();
	const said = WORDS[word];
	const name = coreName(gpu);
	if (!tierOf.has(name)) fail(`README.md "What works": ${name} is not in docs/data/cores.json`);
	else if (!said) fail(`README.md "What works": ${name} has no status word (${status.slice(0, 40)})`);
	else if (said !== tierOf.get(name)) fail(`README.md "What works" says ${name} is ${word}; docs/data/cores.json says ${tierOf.get(name)}`);
}
for (const c of cores.cores) {
	if (!works.some(([gpu]) => coreName(gpu) === c.name)) fail(`README.md "What works" has no row for ${c.name}`);
}
const [, ...involved] = tableUnder(readme, 'Get involved');
for (const [core, , tier = ''] of involved) {
	const said = WORDS[tier.toLowerCase()];
	if (said !== tierOf.get(core)) fail(`README.md "Get involved" says ${core} is ${tier}; docs/data/cores.json says ${tierOf.get(core)}`);
}

// 2. Every published release has a row in releases.json; `next` is not published.
const rel = json('docs/data/releases.json');
const notesDir = path.join(REPO_ROOT, 'docs', 'releases');
const published = fs
	.readdirSync(notesDir)
	.filter((f) => /^v[\d.]+\.md$/.test(f))
	.filter((f) => !/^\s*>\s*\*\*Draft\b/.test(fs.readFileSync(path.join(notesDir, f), 'utf8')))
	.map((f) => f.replace(/\.md$/, ''));
const rows = new Map(rel.releases.map((r) => [r.version, r]));
for (const v of published) if (!rows.has(v)) fail(`docs/releases/${v}.md is published but docs/data/releases.json has no ${v} row`);
for (const v of rows.keys()) if (!published.includes(v)) fail(`docs/data/releases.json has a ${v} row but docs/releases/${v}.md is missing or a draft`);
if (rel.next && published.includes(rel.next.version)) fail(`docs/data/releases.json: next (${rel.next.version}) is already published; add its row and move next on`);
const suiteIds = new Set(rel.suites.map((s) => s.id));
for (const r of rel.releases) {
	for (const k of Object.keys(r.passed ?? {})) if (!suiteIds.has(k)) fail(`docs/data/releases.json ${r.version}: unknown suite ${k}`);
	if (!r.gl || !r.gles) fail(`docs/data/releases.json ${r.version}: no gl or gles level`);
}
if (rel.suites.length > 6) fail('docs/data/releases.json: more than 6 suites; the chart has 6 colors (--c1 to --c6)');

// 3. README's Conformance table matches the release row its paragraph names.
const confAt = readme.indexOf('### Conformance');
const confVer = /\b(v\d+\.\d+\.\d+)\b/.exec(readme.slice(confAt, confAt + 400))?.[1];
if (!confVer) fail('README.md "Conformance": no release named above the table');
else if (!rows.get(confVer)?.passed) fail(`README.md "Conformance" names ${confVer}, which has no passed counts in docs/data/releases.json`);
else {
	const norm = (s) => s.toLowerCase().replace(/\b(open)?gl\b\s*/g, '').replace(/\s+/g, ' ').trim();
	const byName = new Map(rel.suites.map((s) => [norm(s.name), s.id]));
	const [, ...conf] = tableUnder(readme, 'Conformance');
	for (const [suite, passed] of conf) {
		const id = byName.get(norm(suite));
		const n = Number(passed.replace(/,/g, ''));
		if (!id) fail(`README.md "Conformance": no suite in docs/data/releases.json is named like "${suite}"`);
		else if (rows.get(confVer).passed[id] !== n) fail(`README.md "Conformance" says ${suite} passed ${passed} in ${confVer}; docs/data/releases.json says ${rows.get(confVer).passed[id]}`);
	}
}

// 4. features.json and emulator.json use known states; media.json's files exist.
// the states data.ts's STATE_LEVEL knows
const STATES = new Set(['supported', 'works', 'in progress', 'wanted']);
for (const f of json('docs/data/features.json').features ?? []) {
	if (!STATES.has(f.state)) fail(`docs/data/features.json "${f.what}": unknown state "${f.state}" (${[...STATES].join(', ')})`);
}
const media = json('docs/assets/media/media.json');
const slots = new Set();
for (const f of media.frames) {
	if (!f.slot) fail(`docs/assets/media/media.json "${f.title}": no slot`);
	else if (slots.has(f.slot)) fail(`docs/assets/media/media.json: slot ${f.slot} is used twice`);
	slots.add(f.slot);
	if (f.file && !fs.existsSync(path.join(REPO_ROOT, 'docs/assets/media', f.file))) fail(`docs/assets/media/media.json: ${f.file} is missing`);
	if (f.file && !f.alt) fail(`docs/assets/media/media.json: ${f.file} has no alt text`);
}

// 5. Size budgets for what the site serves.
const STILL = 3 << 20;
const CLIP = 4 << 20;
const OG = 1 << 20;
if (fs.existsSync(DIST)) {
	(function walk(d) {
		for (const e of fs.readdirSync(d, { withFileTypes: true })) {
			const p = path.join(d, e.name);
			if (e.isDirectory()) walk(p);
			else if (/\.(png|jpe?g|webp|gif|avif|svg|webm|mp4)$/i.test(e.name)) {
				const size = fs.statSync(p).size;
				const clip = /\.(webm|mp4|gif)$/i.test(e.name) || (/\.webp$/i.test(e.name) && isAnimatedWebp(p));
				const cap = e.name === 'social-preview.png' ? OG : clip ? CLIP : STILL;
				if (size > cap) fail(`${path.relative(DIST, p)}: ${(size / 2 ** 20).toFixed(1)} MB, over the ${cap >> 20} MB budget`);
			}
		}
	})(DIST);
} else fail(`${DIST}: no build to check; run npm run build first`);

function isAnimatedWebp(p) {
	const head = Buffer.alloc(64);
	const fd = fs.openSync(p, 'r');
	fs.readSync(fd, head, 0, 64, 0);
	fs.closeSync(fd);
	return head.toString('latin1', 12, 16) === 'VP8X' && (head[20] & 0x02) !== 0;
}

// 6. Contrast of the chart tokens in global.css, light and dark.
const css = fs.readFileSync(path.resolve('src/styles/global.css'), 'utf8');
const block = (re) => {
	const m = re.exec(css);
	if (!m) return fail(`global.css: no block for ${re}`), {};
	const body = css.slice(m.index + m[0].length, css.indexOf('}', m.index + m[0].length));
	return Object.fromEntries([...body.matchAll(/(--[\w-]+):\s*(#[0-9a-f]{6})\b/gi)].map((x) => [x[1], x[2].toLowerCase()]));
};
const light = block(/^:root \{/m);
const darkMedia = block(/:root:not\(\[data-theme='light'\]\) \{/);
const dark = block(/^:root\[data-theme='dark'\] \{/m);
for (const k of new Set([...Object.keys(darkMedia), ...Object.keys(dark)])) {
	if (darkMedia[k] !== dark[k]) fail(`global.css: ${k} is ${darkMedia[k]} in the system dark theme but ${dark[k]} in the chosen one`);
}
const lum = (hex) => {
	const c = [1, 3, 5].map((i) => parseInt(hex.slice(i, i + 2), 16) / 255).map((v) => (v <= 0.04045 ? v / 12.92 : ((v + 0.055) / 1.055) ** 2.4));
	return 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2];
};
const ratio = (a, b) => {
	const [x, y] = [lum(a), lum(b)].sort((p, q) => q - p);
	return (x + 0.05) / (y + 0.05);
};
const series = ['--c1', '--c2', '--c3', '--c4', '--c5', '--c6', '--c-ours', '--c-them'];
for (const [mode, t, min] of [['light', light, 2], ['dark', dark, 3]]) {
	const need = (fg, bg, at, why) => {
		if (!t[fg] || !t[bg]) return fail(`global.css (${mode}): no ${!t[fg] ? fg : bg}`);
		const r = ratio(t[fg], t[bg]);
		if (r < at) fail(`global.css (${mode}): ${fg} ${t[fg]} on ${bg} ${t[bg]} is ${r.toFixed(2)}:1, under ${at}:1 (${why})`);
	};
	// light series under 3:1 lean on the legend, direct labels and the table view
	for (const s of series) need(s, '--plate', min, 'a series against the plate');
	for (const s of ['--ink', '--ink-2']) need(s, '--plate', 4.5, 'text on the plate');
	need('--ink-3', '--plate', 4.5, 'small labels on the plate');
	need('--plate-edge', '--plate', 4.5, 'the plate frame and title bar');
	need('--sig-fill-ink', '--c-ours', 3, 'bold labels on our bars');
}

if (errors.length) {
	console.error(`check-data: ${errors.length} problem${errors.length > 1 ? 's' : ''}`);
	for (const e of errors) console.error(`  ${e}`);
	process.exit(1);
}
console.log(`check-data: README, cores.json, releases.json, media.json agree; ${published.length} releases; budgets and contrast OK`);
