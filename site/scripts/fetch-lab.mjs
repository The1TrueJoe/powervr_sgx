// SPDX-License-Identifier: MIT
// Before each build: fetch what the board lab publishes (sgx-lab's rolling
// `lab-data` release) into public/lab/, so the charts and the gallery stay
// current without anyone copying files. The site builds without it.
//
//   perf.json    dev benchmark history, one point per merged commit
//   media.json   the newest good captures, each naming a gallery slot
//   <files>      the captures media.json lists
//
// SGX_LAB_DATA overrides the base URL; SGX_LAB_DATA=off skips the fetch.
import fs from 'node:fs';
import path from 'node:path';

const BASE = process.env.SGX_LAB_DATA ?? 'https://github.com/The1TrueJoe/sgx-lab/releases/download/lab-data/';
const OUT = path.resolve('public/lab');
// a still or a clip bigger than this is left out, so one capture can't bloat the site
export const BUDGET = { still: 3 * 1048576, clip: 4 * 1048576 };
const MEDIA = /^[\w.-]+\.(webp|png|jpg|gif|webm|mp4)$/i;

// the site names boards by chip ("a CE5300 board"), never by the lab's own names
const PRIVATE = /\bea\d(v\d)?\b|\bhc-?\d{3}\b/i;
const scrub = (o) => {
	for (const [k, v] of Object.entries(o)) {
		if (typeof v === 'string' && PRIVATE.test(v)) {
			console.warn(`[lab] dropped ${k}: it names a lab board`);
			delete o[k];
		}
	}
	return o;
};

const get = async (name) => {
	const res = await fetch(new URL(name, BASE), {
		headers: { 'user-agent': 'powervr-sgx-site' },
		redirect: 'follow',
		signal: AbortSignal.timeout(20000),
	});
	if (!res.ok) throw new Error(`${name}: HTTP ${res.status}`);
	return res;
};

fs.rmSync(OUT, { recursive: true, force: true });
if (BASE === 'off') process.exit(0);
fs.mkdirSync(OUT, { recursive: true });

try {
	const perf = await (await get('perf.json')).json();
	if (!Array.isArray(perf.metrics) || !Array.isArray(perf.points)) throw new Error('perf.json: unexpected shape');
	scrub(perf);
	if (perf.board && !/^an? [\w-]+ board$/.test(perf.board)) delete perf.board;
	fs.writeFileSync(path.join(OUT, 'perf.json'), JSON.stringify(perf));
	console.log(`[lab] perf.json: ${perf.points.length} points`);
} catch (e) {
	console.warn(`[lab] no benchmark history (${e.message}); the chart shows its slot`);
}

try {
	const media = await (await get('media.json')).json();
	const kept = [];
	for (const f of media.frames ?? []) {
		scrub(f);
		if (!f.file || !MEDIA.test(f.file) || !f.slot || !f.alt) {
			console.warn(`[lab] skipped a frame without a safe file name, slot or alt text`);
			continue;
		}
		let buf;
		try {
			buf = Buffer.from(await (await get(f.file)).arrayBuffer());
		} catch (e) {
			console.warn(`[lab] ${e.message}; left out`);
			continue;
		}
		const limit = /\.(webm|mp4|gif)$/i.test(f.file) || f.clip ? BUDGET.clip : BUDGET.still;
		if (buf.length > limit) {
			console.warn(`[lab] ${f.file}: ${(buf.length / 1048576).toFixed(1)} MB is over the budget; left out`);
			continue;
		}
		fs.writeFileSync(path.join(OUT, f.file), buf);
		kept.push(f);
	}
	fs.writeFileSync(path.join(OUT, 'media.json'), JSON.stringify({ generated: media.generated, frames: kept }));
	console.log(`[lab] media.json: ${kept.length} frames`);
} catch (e) {
	console.warn(`[lab] no captures (${e.message}); the gallery uses the repository's`);
}
