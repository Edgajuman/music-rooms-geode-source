'use strict';

const assert = require('node:assert/strict');
const { test } = require('node:test');
const manifest = require('../mod.json');
const { forTarget } = require('../tools/prepare-target.cjs');

test('the modern target matches the source manifest', () => {
    assert.deepEqual(forTarget(manifest, '2.2091'), manifest);
});

test('the Geode 5 port keeps the mod identity, settings, and resources', () => {
    const legacy = forTarget(manifest, '2.2081');
    assert.equal(legacy.geode, '5.0.0');
    assert.deepEqual(legacy.gd, { win: '2.2081' });
    assert.deepEqual(legacy.dependencies, { 'geode.node-ids': '>=v1.22.0' });
    const { geode, gd, dependencies, ...featureManifest } = legacy;
    const { geode: baselineGeode, gd: baselineGame, dependencies: baselineDeps, ...baseline } = manifest;
    assert.deepEqual(featureManifest, baseline);
    assert.throws(() => forTarget(manifest, '2.208'), RangeError);
});

test('controlling the PC audio is opt-in', () => {
    assert.equal(manifest.settings['windows-media'].default, false);
    assert.equal(manifest.settings['windows-scene-volume']['enable-if'], 'windows-media');
});
