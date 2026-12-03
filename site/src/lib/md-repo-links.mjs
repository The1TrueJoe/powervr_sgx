// SPDX-License-Identifier: MIT
// A Markdown (mdast) plugin for the repository's own Markdown: relative links
// point at the site's pages or at GitHub, images load from the repository,
// "#123" becomes an issue link, and the first "# Title" is dropped because the
// page shows it in its own header.
import { GITHUB, repoRelOf, rewriteHref } from './paths.mjs';

const ISSUE = /(^|[\s(\[,;])#(\d{1,4})\b/g;

function insideLink(node, ctx) {
	for (let p = ctx.parent(node); p; p = p.type === 'root' ? undefined : ctx.parent(p)) {
		if (p.type === 'link' || p.type === 'linkReference' || p.type === 'heading') return true;
	}
	return false;
}

export function repoLinks() {
	return (factory) => {
		const from = repoRelOf(factory.fileURL);
		if (!from) return null;
		let sawTitle = false;
		return {
			name: 'powervr-sgx-repo-links',
			heading(node, ctx) {
				if (node.depth === 1 && !sawTitle) {
					sawTitle = true;
					ctx.removeNode(node);
				}
			},
			link(node, ctx) {
				const url = rewriteHref(node.url, from);
				if (url !== node.url) ctx.setField(node, 'url', url);
			},
			definition(node, ctx) {
				const url = rewriteHref(node.url, from);
				if (url !== node.url) ctx.setField(node, 'url', url);
			},
			image(node, ctx) {
				const url = rewriteHref(node.url, from, { image: true });
				if (url !== node.url) ctx.setField(node, 'url', url);
			},
			text(node, ctx) {
				if (!node.value.includes('#') || insideLink(node, ctx)) return;
				const parts = [];
				let last = 0;
				for (const m of node.value.matchAll(ISSUE)) {
					const start = m.index + m[1].length;
					if (start > last) parts.push({ type: 'text', value: node.value.slice(last, start) });
					parts.push({
						type: 'link',
						url: `${GITHUB}/issues/${m[2]}`,
						children: [{ type: 'text', value: `#${m[2]}` }],
					});
					last = start + 1 + m[2].length;
				}
				if (!parts.length) return;
				if (last < node.value.length) parts.push({ type: 'text', value: node.value.slice(last) });
				ctx.replaceNode(node, parts);
			},
		};
	};
}
