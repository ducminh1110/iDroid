// SPDX-License-Identifier: GPL-3.0-or-later
const assert = require('node:assert/strict');
const { test } = require('node:test');
const { classifyCache, selectCachesToDelete, pruneCaches } = require('./cache-prune.cjs');

const NOW = Date.parse('2026-12-15T12:00:00Z');
const H = 60 * 60 * 1000;
const M = 60 * 1000;

function entry(id, key, ref, ageCreatedMs, ageAccessedMs = ageCreatedMs, size = 10 * 1024 * 1024) {
    return {
        id,
        key,
        ref,
        created_at: new Date(NOW - ageCreatedMs).toISOString(),
        last_accessed_at: new Date(NOW - ageAccessedMs).toISOString(),
        size_in_bytes: size,
    };
}

test('classifyCache matches specific gpu-patches prefixes before legacy fallback', () => {
    assert.equal(classifyCache('gpu-patches-metal2vulkan-abc')?.group, 'gpu-patches-metal2vulkan');
    assert.equal(classifyCache('gpu-patches-reims-vgpu-def')?.group, 'gpu-patches-reims-vgpu');
    assert.equal(classifyCache('gpu-patches-1234abcd')?.group, 'gpu-patches-legacy');
    assert.equal(classifyCache('gpu2-1234abcd')?.group, 'gpu2-legacy');
    assert.equal(classifyCache('gpu-linux-abcd')?.group, 'gpu-linux');
    assert.equal(classifyCache('gpu-dist-29-abcd')?.group, 'gpu-dist');
    assert.equal(classifyCache('ikernel-base-29-abcd')?.group, 'ikernel-base');
    assert.equal(classifyCache('buildkit-blob-sha256:123'), null);
    assert.equal(classifyCache('setup-go-Linux-x64-1.26'), null);
});

test('keeps newest keepMain entries on main by created_at and respects grace window', () => {
    const caches = [
        entry(1, 'gpu-linux-newest', 'refs/heads/main', 1 * H),
        entry(2, 'gpu-linux-prev', 'refs/heads/main', 2 * H, 1 * M),
        entry(3, 'gpu-linux-old1', 'refs/heads/main', 3 * H, 1 * M),
        entry(4, 'gpu-linux-old2', 'refs/heads/main', 4 * H),
        entry(5, 'gpu-linux-just-now', 'refs/heads/main', 5 * M),
    ];
    // Newest 2 by created_at are #5 (5m) and #1 (1h); #2 (2h), #3 (3h), #4 (4h) are deleted.
    const { toDelete } = selectCachesToDelete(caches, { nowMs: NOW });
    assert.deepEqual(toDelete.map(x => x.cache.id).sort((a, b) => a - b), [2, 3, 4]);

    // If 3 caches were all created within the 15-minute grace window, none are deleted.
    const fresh = [
        entry(10, 'gpu-linux-a', 'refs/heads/main', 1 * M),
        entry(11, 'gpu-linux-b', 'refs/heads/main', 2 * M),
        entry(12, 'gpu-linux-c', 'refs/heads/main', 3 * M),
    ];
    assert.equal(selectCachesToDelete(fresh, { nowMs: NOW }).toDelete.length, 0);
});

test('prunes legacy gpu-patches-* only when both split caches exist on main', () => {
    const legacy = [
        entry(1, 'gpu-patches-oldhash1', 'refs/heads/main', 5 * H),
        entry(2, 'gpu-patches-oldhash2', 'refs/pull/10/merge', 5 * H),
    ];
    // Without split caches on main, keep legacy as fallback.
    assert.equal(selectCachesToDelete(legacy, { nowMs: NOW }).toDelete.length, 0);

    // With only one split cache on main, still keep legacy.
    const partial = [
        ...legacy,
        entry(3, 'gpu-patches-metal2vulkan-aaa', 'refs/heads/main', 1 * H),
    ];
    assert.equal(selectCachesToDelete(partial, { nowMs: NOW }).toDelete.length, 0);

    // With both split caches on main, delete all legacy entries (both main and PR).
    const ready = [
        ...partial,
        entry(4, 'gpu-patches-reims-vgpu-bbb', 'refs/heads/main', 1 * H),
    ];
    const { toDelete } = selectCachesToDelete(ready, { nowMs: NOW });
    assert.deepEqual(toDelete.map(x => x.cache.id).sort((a, b) => a - b), [1, 2]);
});

test('always prunes dead gpu2-* and prunes stale non-main caches by last_accessed_at', () => {
    const caches = [
        entry(1, 'gpu2-dead', 'refs/heads/main', 1 * M),
        entry(2, 'gpu-dist-active-pr', 'refs/pull/42/merge', 20 * H, 2 * H),
        entry(3, 'gpu-dist-stale-pr', 'refs/pull/41/merge', 20 * H, 13 * H),
        entry(4, 'ios-active-pr', 'refs/pull/43/merge', 60 * H, 24 * H),
        entry(5, 'ios-stale-pr', 'refs/pull/44/merge', 60 * H, 49 * H),
        entry(6, 'buildkit-blob-keep', 'refs/heads/main', 200 * H),
    ];
    const { toDelete } = selectCachesToDelete(caches, { nowMs: NOW });
    assert.deepEqual(toDelete.map(x => x.cache.id).sort((a, b) => a - b), [1, 3, 5]);
});

test('pruneCaches deletes selected caches, ignores 404, and respects dryRun', async () => {
    const deleted = [];
    const logs = [];
    const warnings = [];
    const caches = [
        entry(1, 'gpu-linux-1', 'refs/heads/main', 1 * H),
        entry(2, 'gpu-linux-2', 'refs/heads/main', 2 * H),
        entry(3, 'gpu-linux-3', 'refs/heads/main', 3 * H),
        entry(4, 'gpu-linux-4', 'refs/heads/main', 4 * H),
    ];
    const github = {
        paginate: async () => caches,
        rest: {
            actions: {
                getActionsCacheList: () => {},
                deleteActionsCacheById: async ({ cache_id }) => {
                    if (cache_id === 4) {
                        const err = new Error('Not Found');
                        err.status = 404;
                        throw err;
                    }
                    deleted.push(cache_id);
                },
            },
        },
    };
    const core = { info: m => logs.push(m), warning: m => warnings.push(m) };
    const context = { repo: { owner: 'tiann', repo: 'iDroid' }, payload: { repository: { default_branch: 'main' } } };

    // Dry run deletes nothing via API.
    const dry = await pruneCaches({ github, context, core, dryRun: true });
    assert.equal(dry.deletedCount, 2);
    assert.deepEqual(deleted, []);

    // Real run deletes #3 and tolerates 404 on #4 without warning or failing.
    const res = await pruneCaches({ github, context, core, dryRun: false });
    assert.deepEqual(deleted, [3]);
    assert.equal(res.deletedCount, 1);
    assert.equal(res.failedCount, 0);
    assert.equal(warnings.length, 0);
});

test('pruneCaches warns on non-404 delete errors, continues, and handles wrapped pages', async () => {
    const deleted = [];
    const warnings = [];
    const logs = [];
    const caches = [
        entry(1, 'gpu-linux-1', 'refs/heads/main', 1 * H),
        entry(2, 'gpu-linux-2', 'refs/heads/main', 2 * H),
        entry(3, 'gpu-linux-3', 'refs/heads/main', 3 * H),
        entry(4, 'gpu-linux-4', 'refs/heads/main', 4 * H),
    ];
    const github = {
        paginate: async () => [{ total_count: 4, actions_caches: caches }],
        rest: {
            actions: {
                getActionsCacheList: () => {},
                deleteActionsCacheById: async ({ cache_id }) => {
                    if (cache_id === 3) {
                        const err = new Error('Internal Server Error');
                        err.status = 500;
                        throw err;
                    }
                    deleted.push(cache_id);
                },
            },
        },
    };
    const core = { info: m => logs.push(m), warning: m => warnings.push(m) };
    const context = { repo: { owner: 'tiann', repo: 'iDroid' }, payload: {} };

    const res = await pruneCaches({ github, context, core, dryRun: false });
    assert.deepEqual(deleted, [4]);
    assert.equal(res.deletedCount, 1);
    assert.equal(res.failedCount, 1);
    assert.equal(warnings.length, 1);
    assert.match(logs.join('\n'), /1 failed/);
});
