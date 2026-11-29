// Source artwork for the bundled PNGs. Not used by the game or EdgaBot.
// Run from the workspace with @resvg/resvg-wasm installed. Optional icon names select outputs.
const { Resvg, initWasm } = require('@resvg/resvg-wasm');
const path = require('node:path');
const fs = require('node:fs');

const icons = {
    music: '<path d="M9 18V5l11-2v13M9 9l11-2"/><ellipse cx="6" cy="18" rx="3" ry="2.5"/><ellipse cx="17" cy="16" rx="3" ry="2.5"/>',
    headphones: '<path d="M3 14v-2a9 9 0 0 1 18 0v2"/><rect x="3" y="13" width="4" height="7" rx="2"/><rect x="17" y="13" width="4" height="7" rx="2"/>',
    rooms: '<path d="M16 21v-2a4 4 0 0 0-4-4H6a4 4 0 0 0-4 4v2m20 0v-2a4 4 0 0 0-3-3.85M16.5 3.13a4 4 0 0 1 0 7.74"/><circle cx="9" cy="7" r="4"/>',
    user: '<path d="M20 21v-2a4 4 0 0 0-4-4H8a4 4 0 0 0-4 4v2"/><circle cx="12" cy="7" r="4"/>',
    close: '<path d="M6 6l12 12M18 6 6 18"/>',
    prev: '<path d="m15 5-7 7 7 7"/>',
    next: '<path d="m9 5 7 7-7 7"/>',
    play: '<path fill="white" stroke-linejoin="round" d="M7 4.6 20 12 7 19.4Z"/>',
    pause: '<rect x="6.5" y="5" width="2.8" height="14" rx="1" fill="white" stroke="none"/><rect x="14.7" y="5" width="2.8" height="14" rx="1" fill="white" stroke="none"/>',
    back: '<path d="M5 5v14"/><path fill="white" stroke-linejoin="round" d="M19 5.3 8.4 12 19 18.7Z"/>',
    skip: '<path d="M19 5v14"/><path fill="white" stroke-linejoin="round" d="M5 5.3 15.6 12 5 18.7Z"/>',
    plus: '<path d="M12 5v14M5 12h14"/>',
    minus: '<path d="M5 12h14"/>',
    loop: '<path d="m16 3 4 4-4 4M20 7H7a4 4 0 0 0-4 4v1m5 9-4-4 4-4m-4 4h13a4 4 0 0 0 4-4v-1"/>',
    volume: '<path d="M3 9v6h4l5 4V5L7 9H3Zm12 1a3 3 0 0 1 0 4m2.5-6.5a6 6 0 0 1 0 9"/>',
    heart: '<path d="M20.35 5.45a5.05 5.05 0 0 0-7.14 0L12 6.66l-1.21-1.21a5.05 5.05 0 0 0-7.14 7.14L12 20.9l8.35-8.31a5.05 5.05 0 0 0 0-7.14Z"/>',
    'heart-fill': '<path fill="white" d="M20.35 5.45a5.05 5.05 0 0 0-7.14 0L12 6.66l-1.21-1.21a5.05 5.05 0 0 0-7.14 7.14L12 20.9l8.35-8.31a5.05 5.05 0 0 0 0-7.14Z"/>',
    list: '<path d="M3.75 5.5h16.5m-16.5 6h10m-10 6h8m6 2.25v-7.5l4 2.3"/>',
    shuffle: '<path d="M3 6h2c5.2 0 8.8 12 14 12h2m-4-4 4 4-4 4M3 18h2c1.58 0 3.02-1.08 4.36-2.6M14.7 8.6C16.01 7.06 17.43 6 19 6h2m-4-4 4 4-4 4"/>',
};

(async () => {
    const requested = process.argv.slice(2);
    if (requested.some(name => !Object.hasOwn(icons,name))) throw new Error('Unknown icon name.');
    await initWasm(fs.readFileSync(require.resolve('@resvg/resvg-wasm/index_bg.wasm')));
    for (const name of requested.length ? requested : Object.keys(icons)) {
        const svg = '<svg xmlns="http://www.w3.org/2000/svg" width="72" height="72" viewBox="0 0 24 24"><g fill="none" stroke="white" stroke-width="1.85" stroke-linecap="round" stroke-linejoin="round">'+icons[name]+'</g></svg>';
        const image = new Resvg(svg);
        const png = image.render();
        try { fs.writeFileSync(path.join(__dirname,'..','resources','mr-ui-' + name + '.png'),png.asPng()); }
        finally { png.free(); image.free(); }
    }
})().catch(error => { console.error(error); process.exitCode = 1; });
