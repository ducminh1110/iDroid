// SPDX-License-Identifier: GPL-3.0-or-later
const fs = require('node:fs');

const HOUR_MS = 60 * 60 * 1000;
const MAIN_GRACE_MS = 15 * 60 * 1000;

// Rules are matched in order (more specific prefixes first).
// Unmatched prefixes (e.g. buildkit-blob-*, setup-go-*) are left untouched.
const RULES = [
    { prefix: 'gpu-linux-', group: 'gpu-linux', keepMain: 2, maxNonMainAgeHours: 12 },
    { prefix: 'gpu-patches-metal2vulkan-', group: 'gpu-patches-metal2vulkan', keepMain: 2, maxNonMainAgeHours: 12 },
    { prefix: 'gpu-patches-reims-vgpu-', group: 'gpu-patches-reims-vgpu', keepMain: 2, maxNonMainAgeHours: 12 },
    { prefix: 'gpu-patches-', group: 'gpu-patches-legacy', legacy: true, requireGroupsOnMain: ['gpu-patches-metal2vulkan', 'gpu-patches-reims-vgpu'] },
    { prefix: 'gpu2-', group: 'gpu2-legacy', legacy: true },
    { prefix: 'gpu-dist-', group: 'gpu-dist', keepMain: 3, maxNonMainAgeHours: 12 },
    { prefix: 'driver-', group: 'driver', keepMain: 3, maxNonMainAgeHours: 12 },
    { prefix: 'ikernel-base-', group: 'ikernel-base', keepMain: 4, maxNonMainAgeHours: 12 },
    { prefix: 'ios-', group: 'ios', keepMain: 4, maxNonMainAgeHours: 48 },
    { prefix: 'bundle-', group: 'bundle', keepMain: 4, maxNonMainAgeHours: 48 },
    { prefix: 'guest-', group: 'guest', keepMain: 4, maxNonMainAgeHours: 48 },
];

function classifyCache(key) {
    if (typeof key !== 'string') return null;
    for (const rule of RULES) {
        if (key.startsWith(rule.prefix)) return rule;
    }
    return null;
}

function parseTimeMs(value) {
    if (!value) return 0;
    const ms = Date.parse(value);
    return Number.isFinite(ms) ? ms : 0;
}

function compareNewestCreated(a, b) {
    return (
        parseTimeMs(b.created_at) - parseTimeMs(a.created_at)
        || parseTimeMs(b.last_accessed_at) - parseTimeMs(a.last_accessed_at)
        || (b.id ?? 0) - (a.id ?? 0)
    );
}

function selectCachesToDelete(caches, options = {}) {
    const defaultBranch = options.defaultBranch || 'main';
    const mainRef = `refs/heads/${defaultBranch}`;
    const nowMs = options.nowMs ?? Date.now();
    const mainGraceMs = options.mainGraceMs ?? MAIN_GRACE_MS;

    const groups = new Map();
    for (const cache of caches) {
        const rule = classifyCache(cache.key);
        if (!rule) continue;
        let bucket = groups.get(rule.group);
        if (!bucket) {
            bucket = { rule, main: [], other: [] };
            groups.set(rule.group, bucket);
        }
        if (cache.ref === mainRef) bucket.main.push(cache);
        else bucket.other.push(cache);
    }

    const toDelete = [];
    const stats = {};

    for (const [groupName, { rule, main, other }] of groups.entries()) {
        const del = [];
        if (rule.legacy) {
            const ready = !rule.requireGroupsOnMain
                || rule.requireGroupsOnMain.every(req => (groups.get(req)?.main.length ?? 0) > 0);
            if (ready) {
                for (const c of [...main, ...other]) {
                    del.push({ cache: c, group: groupName, reason: 'legacy prefix' });
                }
            }
        } else {
            const sortedMain = [...main].sort(compareNewestCreated);
            for (let i = rule.keepMain; i < sortedMain.length; i += 1) {
                const c = sortedMain[i];
                const createdMs = parseTimeMs(c.created_at);
                if (createdMs > 0 && nowMs - createdMs < mainGraceMs) continue;
                del.push({ cache: c, group: groupName, reason: `exceeds keepMain=${rule.keepMain}` });
            }
            const cutoffMs = nowMs - rule.maxNonMainAgeHours * HOUR_MS;
            for (const c of other) {
                const lastUsedMs = parseTimeMs(c.last_accessed_at) || parseTimeMs(c.created_at);
                if (lastUsedMs > 0 && lastUsedMs < cutoffMs) {
                    del.push({ cache: c, group: groupName, reason: `non-main unused >${rule.maxNonMainAgeHours}h` });
                }
            }
        }

        const totalEntries = main.length + other.length;
        const totalBytes = [...main, ...other].reduce((sum, c) => sum + (c.size_in_bytes || 0), 0);
        const deleteBytes = del.reduce((sum, item) => sum + (item.cache.size_in_bytes || 0), 0);
        stats[groupName] = {
            totalEntries,
            totalBytes,
            deleteEntries: del.length,
            deleteBytes,
            keptEntries: totalEntries - del.length,
            keptBytes: totalBytes - deleteBytes,
        };
        toDelete.push(...del);
    }

    return { toDelete, stats };
}

function formatMiB(bytes) {
    return `${(bytes / (1024 * 1024)).toFixed(1)} MiB`;
}

function renderSummary({ beforeCount, beforeBytes, deletedCount, deletedBytes, failedCount, dryRun, stats }) {
    const lines = [
        `### Actions cache prune${dryRun ? ' (dry run)' : ''}`,
        '',
        `- Before: **${beforeCount}** caches (**${formatMiB(beforeBytes)}**)`,
        `- ${dryRun ? 'Would delete' : 'Deleted'}: **${deletedCount}** caches (**${formatMiB(deletedBytes)}**)`
            + (failedCount ? ` (${failedCount} failed)` : ''),
        `- After: **${beforeCount - deletedCount}** caches (**${formatMiB(beforeBytes - deletedBytes)}**)`,
        '',
        '| Group | Total | Kept | Deleted | Reclaimed |',
        '| --- | ---: | ---: | ---: | ---: |',
    ];
    for (const [group, s] of Object.entries(stats).sort((a, b) => b[1].totalBytes - a[1].totalBytes)) {
        lines.push(`| ${group} | ${s.totalEntries} (${formatMiB(s.totalBytes)}) | ${s.keptEntries} (${formatMiB(s.keptBytes)}) | ${s.deleteEntries} | ${formatMiB(s.deleteBytes)} |`);
    }
    lines.push('');
    return lines.join('\n');
}

async function pruneCaches({ github, context, core, dryRun = false }) {
    const { owner, repo } = context.repo;
    const defaultBranch = context.payload?.repository?.default_branch || 'main';
    const raw = await github.paginate(github.rest.actions.getActionsCacheList, {
        owner,
        repo,
        per_page: 100,
    });
    const caches = raw.flatMap(item => (Array.isArray(item?.actions_caches) ? item.actions_caches : item ? [item] : []));

    const beforeBytes = caches.reduce((sum, c) => sum + (c.size_in_bytes || 0), 0);
    const { toDelete, stats } = selectCachesToDelete(caches, { defaultBranch });

    core.info(`Found ${caches.length} caches (${formatMiB(beforeBytes)}); selected ${toDelete.length} to prune.`);

    const actualByGroup = new Map();
    for (const groupName of Object.keys(stats)) {
        actualByGroup.set(groupName, { deletedEntries: 0, deletedBytes: 0 });
    }

    let deletedCount = 0;
    let deletedBytes = 0;
    let failedCount = 0;

    for (const item of toDelete) {
        const { cache, group, reason } = item;
        const size = cache.size_in_bytes || 0;
        const rec = actualByGroup.get(group);
        if (dryRun) {
            core.info(`[dry-run] delete #${cache.id} (${group}, ${cache.ref}, ${formatMiB(size)}, ${reason}): ${cache.key}`);
            deletedCount += 1;
            deletedBytes += size;
            rec.deletedEntries += 1;
            rec.deletedBytes += size;
            continue;
        }
        try {
            await github.rest.actions.deleteActionsCacheById({
                owner,
                repo,
                cache_id: cache.id,
            });
            deletedCount += 1;
            deletedBytes += size;
            rec.deletedEntries += 1;
            rec.deletedBytes += size;
            core.info(`deleted #${cache.id} (${group}, ${cache.ref}, ${formatMiB(size)}, ${reason}): ${cache.key}`);
        } catch (err) {
            if (err && err.status === 404) {
                core.info(`already gone #${cache.id} (${cache.key})`);
            } else {
                failedCount += 1;
                core.warning(`failed to delete #${cache.id} (${cache.key}): ${err.message || err}`);
            }
        }
    }

    const finalStats = {};
    for (const [groupName, s] of Object.entries(stats)) {
        const rec = actualByGroup.get(groupName);
        finalStats[groupName] = {
            totalEntries: s.totalEntries,
            totalBytes: s.totalBytes,
            deleteEntries: rec.deletedEntries,
            deleteBytes: rec.deletedBytes,
            keptEntries: s.totalEntries - rec.deletedEntries,
            keptBytes: s.totalBytes - rec.deletedBytes,
        };
    }

    const summary = renderSummary({
        beforeCount: caches.length,
        beforeBytes,
        deletedCount,
        deletedBytes,
        failedCount,
        dryRun,
        stats: finalStats,
    });
    core.info(summary);
    if (process.env.GITHUB_STEP_SUMMARY) {
        fs.appendFileSync(process.env.GITHUB_STEP_SUMMARY, `${summary}\n`);
    }
    return { beforeCount: caches.length, beforeBytes, deletedCount, deletedBytes, failedCount };
}

module.exports = {
    RULES,
    classifyCache,
    selectCachesToDelete,
    renderSummary,
    pruneCaches,
};
