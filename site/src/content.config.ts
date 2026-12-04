// SPDX-License-Identifier: MIT
// The site renders the repository's own Markdown at build time, so there is one
// copy of every document: docs/ for the docs, docs/releases/ for the release notes.
import { defineCollection } from 'astro:content';
import { glob } from 'astro/loaders';
import { DOC_PATTERNS, docId } from './lib/paths.mjs';

const docs = defineCollection({
	loader: glob({
		base: '../docs',
		pattern: DOC_PATTERNS,
		generateId: ({ entry }) => docId(entry) || 'index',
	}),
});

const releases = defineCollection({
	loader: glob({
		base: '../docs/releases',
		pattern: 'v*.md',
		generateId: ({ entry }) => entry.replace(/\.md$/, ''),
	}),
});

export const collections = { docs, releases };
