// SPDX-License-Identifier: MIT
// How the docs are grouped on the site. A document missing from these lists
// still gets a page, under "More".
import { getCollection, type CollectionEntry } from 'astro:content';
import { docDescriptions, summaryOf, titleOf } from './repo';

export const GROUPS: { title: string; blurb: string; ids: string[] }[] = [
	{
		title: 'Using it',
		blurb: 'Installing, testing on your own machine, and what to expect.',
		ids: [
			'install',
			'chips',
			'devices/cedarview',
			'devices/ce5300',
			'devices/clovertrail',
			'devices/omap3',
			'devices/allwinner',
			'devices/ce4100',
			'testing-cedarview',
			'main-merge',
			'perf',
			'piglit',
			'gl3',
		],
	},
	{
		title: 'The hardware',
		blurb: 'How the SGX545 works, as learned and proven on real boards.',
		ids: ['state', 'isa', 'pds', 'tex', 'notes', 'srvinit', 'gen'],
	},
	{
		title: 'The microkernel',
		blurb: 'The open firmware that runs on the GPU’s own processor.',
		ids: ['ukernel', 'usse-format', 'ukernel-decisions', 'ukernel-tooling', 'ukfw-features-migration'],
	},
	{
		title: 'The drivers',
		blurb: 'The kernel driver, its uAPI, the Mesa driver and its compiler.',
		ids: [
			'drm-driver',
			'uapi',
			'uapi/rev3-commands',
			'winsys',
			'compiler-gl3',
			'compiler-upstream',
			'driver-upstream',
			'upstream-readiness',
		],
	},
	{
		title: 'Video',
		blurb: 'H.264 decoding on the MSVDX block.',
		ids: ['video', 'msvdx', 'msvdx-userspace', 'msvdx-clovertrail'],
	},
	{
		title: 'Porting',
		blurb: 'Bringing up another SGX core or board.',
		ids: [
			'cores',
			'porting',
			'porting/first-output',
			'porting/kernel',
			'porting/microkernel',
			'porting/isa',
			'porting/state',
			'porting/mesa',
			'porting/cores/sgx530',
			'porting/cores/sgx530-host-tiling',
			'porting/cores/clovertrail',
		],
	},
	{
		title: 'Process',
		blurb: 'Clean-room rules, releases, and how the work is logged.',
		ids: ['cleanroom', 'cleanroom-coverage', 'releasing', 'log/buildlog'],
	},
];

export interface DocLink {
	id: string;
	title: string;
	file: string;
	description: string;
	href: string;
}

export interface DocGroup {
	title: string;
	blurb: string;
	docs: DocLink[];
}

let cache: Promise<{ groups: DocGroup[]; all: CollectionEntry<'docs'>[] }> | undefined;

export function docNav() {
	cache ??= (async () => {
		const all = (await getCollection('docs')).filter((d) => d.id !== 'index');
		const described = docDescriptions();
		const link = (d: CollectionEntry<'docs'>): DocLink => {
			const file = d.filePath ? d.filePath.replace(/^.*?\bdocs\//, '') : `${d.id}.md`;
			return {
				id: d.id,
				title: titleOf(d.body, file),
				file,
				description: described.get(file) ?? summaryOf(d.body, 140),
				href: d.id === 'install' ? '/install/' : `/docs/${d.id}/`,
			};
		};
		const byId = new Map(all.map((d) => [d.id, d]));
		const placed = new Set<string>();
		const groups: DocGroup[] = GROUPS.map((g) => ({
			title: g.title,
			blurb: g.blurb,
			docs: g.ids.flatMap((id) => {
				const d = byId.get(id);
				if (!d) return [];
				placed.add(id);
				return [link(d)];
			}),
		})).filter((g) => g.docs.length);
		const rest = all.filter((d) => !placed.has(d.id)).sort((a, b) => a.id.localeCompare(b.id));
		if (rest.length) groups.push({ title: 'More', blurb: 'Everything else in docs/.', docs: rest.map(link) });
		return { groups, all };
	})();
	return cache;
}
