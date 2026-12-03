// SPDX-License-Identifier: MIT
// Fails when a page in dist/ links to a page or file of the site that doesn't
// exist, or to an anchor that isn't on the page. External links aren't fetched.
import fs from 'node:fs';
import path from 'node:path';

const DIST = path.resolve(process.argv[2] ?? 'dist');
const BASE = '/powervr_sgx';

const pages = [];
(function walk(d) {
	for (const e of fs.readdirSync(d, { withFileTypes: true })) {
		const p = path.join(d, e.name);
		if (e.isDirectory()) walk(p);
		else if (e.name.endsWith('.html')) pages.push(p);
	}
})(DIST);

const ids = new Map();
const idsOf = (file) => {
	if (!ids.has(file)) {
		const html = fs.readFileSync(file, 'utf8');
		ids.set(file, new Set([...html.matchAll(/\sid="([^"]+)"/g)].map((m) => m[1])));
	}
	return ids.get(file);
};

const resolve = (urlPath) => {
	if (!urlPath.startsWith(BASE)) return null;
	let p = decodeURIComponent(urlPath.slice(BASE.length)) || '/';
	const f = path.join(DIST, p);
	if (p.endsWith('/')) return fs.existsSync(path.join(f, 'index.html')) ? path.join(f, 'index.html') : null;
	if (fs.existsSync(f) && fs.statSync(f).isFile()) return f;
	if (fs.existsSync(path.join(f, 'index.html'))) return path.join(f, 'index.html');
	return null;
};

let bad = 0;
for (const page of pages) {
	const html = fs.readFileSync(page, 'utf8');
	const rel = '/' + path.relative(DIST, page).replace(/\\/g, '/');
	for (const m of html.matchAll(/\s(?:href|src)="([^"]+)"/g)) {
		const raw = m[1].replace(/&amp;/g, '&');
		if (/^(https?:|mailto:|data:)/.test(raw) || raw.startsWith('//')) continue;
		const [p, hash] = raw.split('#');
		const target = p ? resolve(p) : page;
		if (!target) {
			console.error(`${rel}: broken link ${raw}`);
			bad++;
		} else if (hash && target.endsWith('.html') && !idsOf(target).has(decodeURIComponent(hash))) {
			console.error(`${rel}: no #${hash} on ${raw.split('#')[0] || 'this page'}`);
			bad++;
		}
	}
}
console.log(`${pages.length} pages checked, ${bad} broken links`);
process.exit(bad ? 1 : 0);
