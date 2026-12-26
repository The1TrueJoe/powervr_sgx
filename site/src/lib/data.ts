// SPDX-License-Identifier: MIT
// The numbers behind the charts, read from the repository at build time
// (docs/data/*.json and README.md's tables), so a chart never needs editing.
import fs from 'node:fs';
import path from 'node:path';
import { REPO_ROOT, githubUrl, rewriteHref } from './paths.mjs';
import { GITHUB, coresData, plainMd, resultsTable, tableUnder, type Level } from './repo';

const json = (rel: string) => JSON.parse(fs.readFileSync(path.join(REPO_ROOT, rel), 'utf8'));

export interface Suite {
	id: string;
	name: string;
}
export interface ReleaseRow {
	version: string;
	gl: string;
	gles: string;
	passed?: Record<string, number>;
}
export interface ReleasesData {
	suites: Suite[];
	releases: ReleaseRow[];
	next?: { version: string; gl: string; gles: string; note: string };
}

/** docs/data/releases.json: API level and conformance per release. */
export function releasesData(): ReleasesData {
	return json('docs/data/releases.json');
}

export interface Feature {
	what: string;
	state: string;
	home: boolean;
	note: string;
}
// check-data.mjs accepts these states only
const STATE_LEVEL: Record<string, Level> = { supported: 4, works: 3, 'in progress': 2, wanted: 1 };
export const levelOfState = (s: string): Level => STATE_LEVEL[s] ?? 1;

/** docs/data/features.json: what the SGX545 does. */
export function featuresData(): Feature[] {
	return json('docs/data/features.json').features;
}

export interface Frame {
	file?: string;
	slot?: string;
	title: string;
	alt?: string;
	caption: string;
	taken?: string;
	wanted?: string;
	/** a capture the lab published (served from /lab/), not one in the repository */
	lab?: boolean;
}

// What scripts/fetch-lab.mjs left in public/lab/ before the build, or null.
const LAB_DIR = path.join(process.cwd(), 'public', 'lab');
const labJson = (name: string) => {
	try {
		return JSON.parse(fs.readFileSync(path.join(LAB_DIR, name), 'utf8'));
	} catch {
		return null;
	}
};

/**
 * The gallery: docs/assets/media/media.json, with each of the lab's newest
 * captures (public/lab/media.json) in place of the repository's frame for the
 * same slot, and any new slot added at the end. Rows with no file are wanted.
 */
export function framesData(): Frame[] {
	const repo: Frame[] = json('docs/assets/media/media.json').frames;
	const lab: Frame[] = (labJson('media.json')?.frames ?? []).map((f: Frame) => ({ ...f, lab: true }));
	const out = repo.map((r) => lab.find((l) => l.slot && l.slot === r.slot) ?? r);
	for (const l of lab) if (!out.includes(l)) out.push(l);
	return out;
}

const num = (s: string) => parseFloat(s.replace(/,/g, ''));
const numbersIn = (s: string) => (plainMd(s).match(/\d[\d,]*(?:\.\d+)?/g) ?? []).map(num);
// The figure itself: the bold part if there is one, else the cell up to its first ", ".
const figurePart = (cell: string) => /\*\*([^*]+)\*\*/.exec(cell)?.[1] ?? cell.split(/,\s(?=\D)/)[0];

export interface Versus {
	what: string;
	unit: string;
	better: 'lower' | 'higher';
	ours: [number, number];
	theirs: number;
	oursText: string;
	theirsText: string;
	verdict: string;
}

/**
 * README.md's "Results" table as number pairs: the render job, the dEQP-GLES2
 * passes and Minecraft's frame rate, this driver against Intel's.
 */
export function versusIntel(): Versus[] {
	const kinds = [
		{ re: /render job/i, unit: 'µs', better: 'lower' as const },
		{ re: /dEQP/i, unit: 'tests', better: 'higher' as const },
		{ re: /Minecraft/i, unit: 'FPS', better: 'higher' as const },
	];
	const out: Versus[] = [];
	for (const [what, oursCell, theirsCell] of resultsTable()) {
		const k = kinds.find((k) => k.re.test(what));
		if (!k) continue;
		const o = numbersIn(figurePart(oursCell));
		const t = numbersIn(figurePart(theirsCell));
		if (!o.length || !t.length) continue;
		const ours: [number, number] = [o[0], o[1] ?? o[0]];
		const theirs = t[0];
		const mid = (ours[0] + ours[1]) / 2;
		let verdict: string;
		if (theirs >= ours[0] && theirs <= ours[1] && ours[0] !== ours[1]) verdict = 'On par';
		else if (k.better === 'lower') {
			const pct = Math.round(((theirs - mid) / theirs) * 100);
			verdict = pct > 0 ? `${pct}% faster` : pct < 0 ? `${-pct}% slower` : 'Same';
		} else if (k.unit === 'tests') {
			const d = Math.round(mid - theirs);
			verdict = d > 0 ? `${d.toLocaleString('en-US')} more` : d < 0 ? `${(-d).toLocaleString('en-US')} fewer` : 'Same';
		} else {
			const pct = Math.round(((mid - theirs) / theirs) * 100);
			verdict = pct > 0 ? `${pct}% faster` : pct < 0 ? `${-pct}% slower` : 'Same';
		}
		const fmt = (a: number, b: number) =>
			a === b ? a.toLocaleString('en-US') : `${a.toLocaleString('en-US')} to ${b.toLocaleString('en-US')}`;
		out.push({
			what: plainMd(what).replace(/\s*\([^)]*\)/g, ''),
			unit: k.unit,
			better: k.better,
			ours,
			theirs,
			oursText: fmt(ours[0], ours[1]),
			theirsText: theirs.toLocaleString('en-US'),
			verdict,
		});
	}
	return out;
}

/** The highest API of Intel's driver, from the "Highest API" row: { gl, gles }. */
export function intelApi(): { gl?: string; gles?: string } {
	const row = resultsTable().find(([what]) => /highest api/i.test(what));
	const text = row ? plainMd(row[2]) : '';
	return {
		gles: /OpenGL ES (\d\.\d)/.exec(text)?.[1],
		gl: /OpenGL (?!ES)(\d\.\d)/.exec(text)?.[1],
	};
}

export interface CoreInfo {
	id: string;
	name: string;
	tier: string;
	level: Level;
	isa: string;
	platforms: string;
	kernel: string;
	microkernel: string;
	mesa: string;
	issue?: number;
	people: string[];
}

const TIER_LEVEL: Record<string, Level> = { supported: 4, experimental: 3, 'bring-up': 2, wanted: 1 };

/** Each core's tracking issue, from README.md's "Get involved" table. */
function trackingIssues(): Map<string, number> {
	const out = new Map<string, number>();
	try {
		const [, ...rows] = tableUnder('README.md', 'Get involved');
		for (const r of rows) {
			const n = /issues\/(\d+)/.exec(r[r.length - 1])?.[1] ?? /#(\d+)/.exec(r[r.length - 1])?.[1];
			if (n) out.set(plainMd(r[0]).toUpperCase(), +n);
		}
	} catch {
		// a README without the table: the site just shows no issue links
	}
	return out;
}

/** README.md's "Thanks": each GitHub name with what they're thanked for. */
export function thanks(): { login: string; url: string; for: string }[] {
	const readme = fs.readFileSync(path.join(REPO_ROOT, 'README.md'), 'utf8');
	const at = readme.search(/^## Thanks\s*$/m);
	if (at < 0) return [];
	const rest = readme.slice(at).split('\n').slice(1).join('\n');
	const text = rest.split(/\n## |\n<a /)[0].replace(/\s+/g, ' ');
	const re = /\[@([\w-]+)\]\((https:\/\/github\.com\/[\w-]+)\)/g;
	const hits = [...text.matchAll(re)];
	return hits.map((h, i) => {
		const end = hits[i + 1]?.index ?? text.length;
		const tail = text.slice((h.index ?? 0) + h[0].length, end);
		const what = /^\s*(?:and the [^,]*?)?\s*for (.*?)(?:,\s*(?:and\s*)?$|,?\s*and\s*$|\.\s*$|$)/.exec(tail)?.[1] ?? '';
		return { login: h[1], url: h[2], for: plainMd(what).replace(/[,\s]+$/, '') };
	});
}

/** The cores with a matrix row in docs/data/cores.json, with issues and credits. */
export function coreInfo(): { cores: CoreInfo[]; wanted: string[] } {
	const d = coresData();
	const issues = trackingIssues();
	const people = thanks();
	const cores: CoreInfo[] = [];
	const wanted: string[] = [];
	for (const c of d.cores) {
		if (c.matrix === false || c.tier === 'wanted') {
			wanted.push(c.name);
			continue;
		}
		cores.push({
			id: c.id,
			name: c.name,
			tier: c.tier,
			level: TIER_LEVEL[c.tier] ?? 1,
			isa: c.isa ?? '',
			platforms: c.platforms ?? '',
			kernel: c.kernel ?? '',
			microkernel: c.microkernel ?? '',
			mesa: c.mesa ?? '',
			issue: issues.get(c.name.toUpperCase()),
			people: people.filter((p) => new RegExp(`\\b${c.name}\\b`, 'i').test(p.for)).map((p) => p.login),
		});
	}
	return { cores, wanted };
}

export const issueUrl = (n: number) => `${GITHUB}/issues/${n}`;

export interface LabPerf {
	generated?: string;
	board?: string;
	metrics: { id: string; label: string; unit: string; better: 'lower' | 'higher' }[];
	points: { sha: string; date: string; pr?: number; values: Record<string, number> }[];
}

/**
 * The board lab's dev benchmark history (sgx-lab's perf-sgx545.json, fetched before
 * the build by scripts/fetch-lab.mjs), or null: the chart then shows its slot.
 */
export async function labPerf(): Promise<LabPerf | null> {
	const d = labJson('perf.json') as LabPerf | null;
	if (!d || !Array.isArray(d.metrics) || !Array.isArray(d.points)) return null;
	d.points.sort((a, b) => a.date.localeCompare(b.date));
	return d;
}

/** A round upper bound and its ticks, for an axis from zero. */
export function niceScale(max: number, count = 4): { max: number; ticks: number[] } {
	if (max <= 0) return { max: 1, ticks: [0, 1] };
	const raw = max / count;
	const mag = 10 ** Math.floor(Math.log10(raw));
	const step = [1, 2, 2.5, 5, 10].map((m) => m * mag).find((s) => s >= raw) ?? 10 * mag;
	const top = Math.ceil(max / step) * step;
	const ticks: number[] = [];
	for (let v = 0; v <= top + step / 2; v += step) ticks.push(+v.toFixed(6));
	return { max: top, ticks };
}

/** 1,284 under 10,000; 12K above. */
export const fmtTick = (v: number) =>
	v >= 10000 ? `${+(v / 1000).toFixed(1)}K` : v.toLocaleString('en-US', { maximumFractionDigits: 1 });

export interface EmuProfile {
	core: string;
	state: string;
	by?: string;
	note: string;
}
/** docs/data/emulator.json: the cores tools/sgxemu can stand in for. */
export function emulatorData(): EmuProfile[] {
	return json('docs/data/emulator.json').profiles;
}

/** A link to a repository Markdown file: its site page when the site renders it and it exists, else GitHub. */
export function repoLink(repoRel: string): string {
	return fs.existsSync(path.join(REPO_ROOT, repoRel)) ? rewriteHref(repoRel, 'README.md') : githubUrl(repoRel);
}
