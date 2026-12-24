// SPDX-License-Identifier: MIT
// Where each file of the repository lands on the site. Shared by the content
// config (entry ids), the Markdown link rewriter and the pages.
import { fileURLToPath } from 'node:url';
import fs from 'node:fs';
import path from 'node:path';

export const REPO = 'The1TrueJoe/powervr_sgx';
export const BRANCH = 'main';
export const GITHUB = `https://github.com/${REPO}`;
export const BASE = '/powervr_sgx';

// Astro runs from site/, and bundles this file, so the repository is found from
// the working directory rather than from this file's URL.
export const REPO_ROOT = (() => {
	for (let d = process.cwd(); ; d = path.dirname(d)) {
		if (fs.existsSync(path.join(d, 'docs', 'README.md')) && fs.existsSync(path.join(d, 'site'))) return d + path.sep;
		if (path.dirname(d) === d) throw new Error('site: run from inside the powervr_sgx repository');
	}
})();
export const DOCS_DIR = path.join(REPO_ROOT, 'docs');

// The Markdown under docs/ that the site renders, relative to docs/.
export const DOC_PATTERNS = ['*.md', 'devices/*.md', 'porting/**/*.md', 'uapi/*.md', 'log/BUILDLOG.md'];

/** docs/porting/cores/sgx530.md -> porting/cores/sgx530; docs/porting/README.md -> porting */
export function docId(rel) {
	return rel
		.replace(/\\/g, '/')
		.replace(/\.md$/i, '')
		.replace(/(^|\/)README$/i, '')
		.replace(/\/$/, '')
		.toLowerCase();
}

/** A site path for a repository-relative Markdown path, or null if the site has no page for it. */
export function sitePathFor(repoRel) {
	const p = repoRel.replace(/\\/g, '/');
	if (p === 'README.md') return '/';
	if (p === 'docs/README.md') return '/docs/';
	if (p === 'docs/INSTALL.md') return '/install/';
	const rel = /^docs\/releases\/(v[^/]+)\.md$/.exec(p);
	if (rel) return `/releases/#${rel[1].replace(/\./g, '-')}`;
	if (!p.startsWith('docs/') || !p.endsWith('.md')) return null;
	const inDocs = p.slice('docs/'.length);
	const rendered =
		/^[^/]+\.md$/.test(inDocs) ||
		inDocs.startsWith('porting/') ||
		/^devices\/[^/]+\.md$/.test(inDocs) ||
		/^uapi\/[^/]+\.md$/.test(inDocs) ||
		inDocs === 'log/BUILDLOG.md';
	return rendered ? `/docs/${docId(inDocs)}/` : null;
}

/** Prefix a site path with the base. */
export function withBase(p) {
	if (/^[a-z]+:/i.test(p) || p.startsWith('#')) return p;
	return BASE + (p.startsWith('/') ? p : '/' + p);
}

/** The GitHub URL for a repository-relative path (a file or a folder). */
export function githubUrl(repoRel, { raw = false } = {}) {
	const p = repoRel.replace(/^\/+/, '');
	if (raw) return `https://raw.githubusercontent.com/${REPO}/${BRANCH}/${p}`;
	const isDir = p === '' || p.endsWith('/') || !/\.[A-Za-z0-9]+$/.test(path.posix.basename(p));
	return `${GITHUB}/${isDir ? 'tree' : 'blob'}/${BRANCH}/${p.replace(/\/$/, '')}`;
}

/**
 * Rewrite a link found in the repository file `fromRepoRel` so it works on the
 * site: Markdown the site renders becomes a site link, anything else in the
 * repository goes to GitHub, and URLs are left alone.
 */
export function rewriteHref(href, fromRepoRel, { image = false } = {}) {
	if (!href || /^[a-z][a-z0-9+.-]*:/i.test(href) || href.startsWith('//')) return href;
	if (href.startsWith('#')) return href;
	const [pathPart, hash = ''] = href.split('#');
	const fromDir = path.posix.dirname(fromRepoRel.replace(/\\/g, '/'));
	let target = path.posix.normalize(path.posix.join(fromDir, decodeURI(pathPart)));
	if (target.startsWith('../')) return href;
	if (target === '.') target = '';
	if (pathPart.endsWith('/') && target) target += '/';
	if (image) return githubUrl(target, { raw: true });
	const site = sitePathFor(target);
	if (site) {
		const [p, ownHash] = site.split('#');
		const h = hash || ownHash;
		return withBase(p) + (h ? `#${h}` : '');
	}
	return githubUrl(target) + (hash ? `#${hash}` : '');
}

/** The repository-relative path of a file URL, or null. */
export function repoRelOf(fileURL) {
	if (!fileURL) return null;
	const abs = fileURL instanceof URL ? fileURLToPath(fileURL) : String(fileURL);
	const rel = path.relative(REPO_ROOT, abs).replace(/\\/g, '/');
	return rel.startsWith('..') ? null : rel;
}
