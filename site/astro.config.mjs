// SPDX-License-Identifier: MIT
import { defineConfig } from 'astro/config';
import { satteri } from '@astrojs/markdown-satteri';
import { repoLinks } from './src/lib/md-repo-links.mjs';

// Served from GitHub Pages at https://telaak.dev/powervr_sgx/, next to the apt
// repository (dists/, pool/, powervr-sgx.gpg), which the Pages workflow adds.
export default defineConfig({
	site: 'https://telaak.dev',
	base: '/powervr_sgx',
	trailingSlash: 'ignore',
	build: { format: 'directory' },
	markdown: {
		processor: satteri({ mdastPlugins: [repoLinks()] }),
		shikiConfig: {
			themes: { light: 'github-light', dark: 'github-dark-dimmed' },
			defaultColor: false,
		},
	},
	vite: {
		server: { fs: { allow: ['..'] } },
	},
});
