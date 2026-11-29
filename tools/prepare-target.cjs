'use strict';

const fs = require('node:fs');
const path = require('node:path');

const manifestPath = path.join(__dirname, '..', 'mod.json');
const targets = new Map([
    ['2.2091', { geode: '6.1.0', nodeIds: '>=v1.23.3' }],
    ['2.2081', { geode: '5.0.0', nodeIds: '>=v1.22.0' }],
]);

function forTarget(manifest, version) {
    const target = targets.get(version);
    if (!target) throw new RangeError(`Unsupported Geometry Dash version: ${version}`);
    return {
        ...manifest,
        geode: target.geode,
        gd: { win: version },
        dependencies: { ...manifest.dependencies, 'geode.node-ids': target.nodeIds },
    };
}

if (require.main === module) {
    const manifest = JSON.parse(fs.readFileSync(manifestPath, 'utf8'));
    fs.writeFileSync(manifestPath, JSON.stringify(forTarget(manifest, process.argv[2]), null, 2) + '\n');
}

module.exports = { forTarget };
