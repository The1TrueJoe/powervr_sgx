// SPDX-License-Identifier: MIT
// Facts the site reads from the repository at build time, so the README, the
// docs and the site never disagree.
import fs from 'node:fs';
import { getCollection } from 'astro:content';
import path from 'node:path';
import { GITHUB, REPO, REPO_ROOT, rewriteHref, withBase } from './paths.mjs';

export { GITHUB, REPO, withBase };

const read = (rel: string) => fs.readFileSync(path.join(REPO_ROOT, rel), 'utf8');

const escapeHtml = (s: string) =>
	s.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;').replace(/"/g, '&quot;');

/** Inline Markdown (bold, code, links, issue numbers) to HTML, links resolved from `from`. */
export function inlineMd(md: string, from = 'README.md', { links = true } = {}): string {
	const code: string[] = [];
	if (!links) md = md.replace(/\[([^\]]+)\]\([^)]+\)/g, '$1');
	let s = md.replace(/`([^`]+)`/g, (_, c) => `\u0000${code.push(c) - 1}\u0000`);
	s = escapeHtml(s);
	s = s.replace(/\[([^\]]+)\]\(([^)\s]+)\)/g, (_, t, u) => {
		const url = u.replace(/&amp;/g, '&');
		// An anchor in a snippet points into the file it came from, which isn't this page.
		const href = url.startsWith('#') ? `${GITHUB}/blob/main/${from}${url}` : rewriteHref(url, from);
		const ext = /^https?:/.test(href) && !href.includes('telaak.dev');
		return `<a href="${href}"${ext ? ' rel="noopener"' : ''}>${t}</a>`;
	});
	s = s.replace(/\*\*([^*]+)\*\*/g, '<strong>$1</strong>');
	if (links) s = s.replace(/(^|[\s(])#(\d{1,4})\b/g, `$1<a href="${GITHUB}/issues/$2">#$2</a>`);
	return s.replace(/\u0000(\d+)\u0000/g, (_, i) => `<code>${escapeHtml(code[+i])}</code>`);
}

/** Markdown to plain text, for summaries. */
export function plainMd(md: string): string {
	return md
		.replace(/`([^`]+)`/g, '$1')
		.replace(/\[([^\]]+)\]\([^)]+\)/g, '$1')
		.replace(/\*\*([^*]+)\*\*/g, '$1')
		.replace(/\s+/g, ' ')
		.trim();
}

/** The rows of the first table under the heading `heading` in a Markdown file. */
export function tableUnder(rel: string, heading: string): string[][] {
	const lines = read(rel).split('\n');
	const at = lines.findIndex((l) => /^#{1,4}\s/.test(l) && l.replace(/^#+\s*/, '').trim() === heading);
	if (at < 0) throw new Error(`${rel}: no heading "${heading}"`);
	const rows: string[][] = [];
	for (let i = at + 1; i < lines.length; i++) {
		const l = lines[i];
		if (/^#{1,4}\s/.test(l)) break;
		if (!l.startsWith('|')) {
			if (rows.length) break;
			continue;
		}
		const cells = l.replace(/^\||\|$/g, '').split(/(?<!\\)\|/).map((c) => c.trim());
		if (cells.every((c) => /^:?-+:?$/.test(c))) continue;
		rows.push(cells);
	}
	if (rows.length < 2) throw new Error(`${rel}: no table under "${heading}"`);
	return rows;
}

export type Level = 1 | 2 | 3 | 4;
export const LEVELS: Record<Level, string> = { 1: 'wanted', 2: 'bring-up', 3: 'works', 4: 'supported' };

function levelOf(status: string): Level {
	const s = plainMd(status).toLowerCase().replace(/^[^a-z]+/, '');
	if (s.startsWith('supported')) return 4;
	if (s.startsWith('works') || s.startsWith('experimental')) return 3;
	if (s.startsWith('in bring-up') || s.startsWith('bring-up')) return 2;
	return 1;
}

export interface GpuRow {
	gpu: string;
	hardware: string;
	status: string;
	level: Level;
	label: string;
	note: string;
}

/** README.md's "What works" table. */
export function gpuTable(): GpuRow[] {
	const [, ...rows] = tableUnder('README.md', 'What works');
	return rows.map(([gpu, hardware, status]) => {
		const level = levelOf(status);
		const note = status.replace(/^[^*]*\*\*[^*]+\*\*[.:,]?\s*/, '');
		// the status's own bold word (Supported, Works, Experimental, In bring-up, Not started)
		const word = status.match(/\*\*([^*]+?)[.:,]?\*\*/)?.[1].toLowerCase();
		return { gpu, hardware, status, level, label: word ?? LEVELS[level], note };
	});
}

export interface CoreRow {
	core: string;
	platforms: string;
	tier: string;
	level: Level;
	note: string;
}

const TIER_LEVEL: Record<string, Level> = { supported: 4, experimental: 3, 'bring-up': 2, wanted: 1 };

/** docs/data/cores.json, the one list of cores, chips and families (docs/CORES.md). */
export function coresData(): any {
	return JSON.parse(read('docs/data/cores.json'));
}

/** Every core with its tier, from docs/data/cores.json. */
export function coresTable(): CoreRow[] {
	const d = coresData();
	return d.cores.map((c: any) => ({
		core: c.name,
		platforms:
			c.platforms ??
			d.chips
				.filter((ch: any) => ch.core === c.id)
				.map((ch: any) => ch.name)
				.join(', '),
		tier: c.tier,
		level: TIER_LEVEL[c.tier] ?? 1,
		note: c.mesa ?? '',
	}));
}

/** README.md's "Games" table. */
export function gamesTable(): { game: string; result: string }[] {
	const [, ...rows] = tableUnder('README.md', 'Games');
	return rows.map(([game, result]) => ({ game, result }));
}

/** README.md's "Conformance" table: the suites and their pass and fail counts. */
export function conformanceTable(): { suite: string; passed: string; failed: string }[] {
	const [, ...rows] = tableUnder('README.md', 'Conformance');
	return rows.map(([suite, passed, failed]) => ({ suite, passed, failed }));
}

/** README.md's "Results" table: [what, this driver, Intel's driver]. */
export function resultsTable(): string[][] {
	const [, ...rows] = tableUnder('README.md', 'Results');
	return rows;
}

/** docs/README.md's index tables, as file -> description. */
export function docDescriptions(): Map<string, string> {
	const out = new Map<string, string>();
	for (const line of read('docs/README.md').split('\n')) {
		const m = /^\|\s*\[[^\]]+\]\(([^)#]+\.md)\)[^|]*\|\s*(.+?)\s*\|\s*$/.exec(line);
		if (m) out.set(m[1].replace(/^\.\//, ''), m[2]);
	}
	if (!out.size) throw new Error('docs/README.md: no index table');
	return out;
}

/** The commands docs/INSTALL.md gives for the apt repository. */
export function aptCommands() {
	const install = read('docs/INSTALL.md');
	const pick = (re: RegExp, what: string) => {
		const m = re.exec(install);
		if (!m) throw new Error(`docs/INSTALL.md: no ${what} command`);
		return m[0].trim();
	};
	const fpr = /`([0-9A-F]{40})`/.exec(install)?.[1] ?? '';
	return {
		key: pick(/^sudo curl -fsSLo \/usr\/share\/keyrings\/powervr-sgx\.gpg \S+$/m, 'key'),
		source: pick(/^printf 'Types: deb.*powervr-sgx\.sources$/m, 'sources'),
		install: pick(/^sudo apt install (?:powervr-sgx|linux-image-\S+ sgx545-firmware mesa-sgx)$/m, 'install'),
		fingerprint: fpr,
	};
}

/** The title of a Markdown document: its first "# " heading. */
export function titleOf(body: string | undefined, fallback: string): string {
	const m = body ? /^#\s+(.+?)\s*#*\s*$/m.exec(body) : null;
	return m ? plainMd(m[1]) : fallback;
}

/** The first paragraph of a Markdown document, as plain text. */
export function summaryOf(body: string | undefined, max = 180): string {
	if (!body) return '';
	for (const block of body.split(/\n\s*\n/)) {
		const b = block.trim();
		if (!b || /^(#|\||```|>|-{3,}|<|!\[)/.test(b) || /^[-*] /.test(b)) continue;
		const text = plainMd(b);
		if (text.length < 30) continue;
		if (text.length <= max) return text;
		// Whole sentences where they fit, so a summary never stops mid-thought.
		let out = '';
		for (const s of text.split(/(?<=[.!?])\s+(?=[A-Z(])/)) {
			if ((out + ' ' + s).length > max) break;
			out += ' ' + s;
		}
		return out.trim() || text.slice(0, text.lastIndexOf(' ', max)) + '…';
	}
	return '';
}

export interface Release {
	tag: string;
	name: string;
	date?: string;
	prerelease: boolean;
	url: string;
	assets: { name: string; size: number; url: string }[];
}

let releaseCache: Promise<Release[]> | undefined;

/**
 * The published releases from the GitHub API. The site still builds without
 * them (offline, or rate-limited): the notes come from docs/releases/.
 */
export function githubReleases(): Promise<Release[]> {
	releaseCache ??= (async () => {
		try {
			const token = process.env.GH_TOKEN || process.env.GITHUB_TOKEN;
			const res = await fetch(`https://api.github.com/repos/${REPO}/releases?per_page=100`, {
				headers: {
					accept: 'application/vnd.github+json',
					'user-agent': 'powervr-sgx-site',
					...(token ? { authorization: `Bearer ${token}` } : {}),
				},
				signal: AbortSignal.timeout(10000),
			});
			if (!res.ok) throw new Error(`HTTP ${res.status}`);
			const data = (await res.json()) as any[];
			return data
				.filter((r) => !r.draft)
				.map((r) => ({
					tag: r.tag_name,
					name: r.name || r.tag_name,
					date: r.published_at,
					prerelease: r.prerelease,
					url: r.html_url,
					assets: (r.assets ?? []).map((a: any) => ({
						name: a.name,
						size: a.size,
						url: a.browser_download_url,
					})),
				}));
		} catch (e) {
			console.warn(`[site] GitHub releases unavailable (${(e as Error).message}); building without them`);
			return [];
		}
	})();
	return releaseCache;
}

/** Compare version tags, newest first. */
export function byVersionDesc(a: string, b: string): number {
	const n = (t: string) => t.replace(/^v/, '').split(/[.~-]/).map((x) => parseInt(x, 10) || 0);
	const [x, y] = [n(a), n(b)];
	for (let i = 0; i < Math.max(x.length, y.length); i++) {
		if ((y[i] ?? 0) !== (x[i] ?? 0)) return (y[i] ?? 0) - (x[i] ?? 0);
	}
	return 0;
}

export const fmtDate = (iso?: string) =>
	iso
		? new Date(iso).toLocaleDateString('en-US', { year: 'numeric', month: 'long', day: 'numeric', timeZone: 'UTC' })
		: '';

/** A draft's notes start with a "> **Draft.**" note (docs/RELEASING.md). */
export const isDraft = (body?: string) => /^\s*>\s*\*\*Draft\b/.test(body ?? '');

/** The release notes of published releases, newest first; drafts are left out. */
export async function publishedNotes() {
	return (await getCollection('releases')).filter((r) => !isDraft(r.body)).sort((a, b) => byVersionDesc(a.id, b.id));
}

/** Whether a repository file exists (main and dev don't always have the same docs). */
export const repoHas = (rel: string) => fs.existsSync(path.join(REPO_ROOT, rel));
