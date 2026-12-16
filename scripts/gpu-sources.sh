#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later

# The upstream sources the GPU path is built from, each at the commit this tree was made
# against (gpu/sources.lock names them), with this tree's changes on top where gpu/patches has
# them:
#   reims-vgpu      the host library (Metal's commands carried out on Vulkan), the guest's
#                   Metal bundle and the wire between them
#   metal2vulkan    the library's Vulkan runtime
#   libadrenotools  the loading of another Vulkan driver in place of the device's (gpu-host
#                   --driver; with its submodule, linkernsbypass)
#   mesa            Mesa, for Turnip: that driver, for the Adreno 6xx and 7xx
#
# This tree's changes to a source are a series of patches in gpu/patches/NAME/: unnumbered
# <slug>.patch files (one change each, written by git format-patch and applied by git am),
# listed in apply order in gpu/patches/NAME/series. Its working copy is on the branch
# idroid: the pinned commit, then what gpu/patches/NAME/prepare.sh does to it where there is
# one (a mechanical step, kept as the program and not as its result), then a commit for each
# patch. refs/idroid/base names the commit the series starts after.
#
#   scripts/gpu-sources.sh        clones what is missing into work/src and applies the patches;
#                                 says of a working copy that is there whether it matches them,
#                                 and applies them anew where it holds no work of its own (the
#                                 patches or the pin changed under it)
#   scripts/gpu-sources.sh save   writes the working copies' commits back to gpu/patches (work
#                                 on the sources there, commit, then save and commit the patches)
# Names after that are the sources it is about, all of them where there is none
# (scripts/gpu-sources.sh reims-vgpu metal2vulkan: the two with patches, and no Mesa).
# IDROID_GPU_SRC names another directory than work/src. gpu/README.md, "The patches", says how
# to change a patch, move to a newer upstream commit and send a patch upstream.
set -eu
. "$(dirname "$0")/../gpu/env.sh"
SOURCES=$(grep -v -e '^#' -e '^$' "$REPO/gpu/sources.lock")
save=
if [ "${1:-}" = save ]; then save=1 && shift; fi
for name in "$@"; do
    if ! echo "$SOURCES" | grep -q "^$name "; then
        echo "gpu-sources.sh: $name is no source of gpu/sources.lock" >&2
        exit 2
    fi
done
status=0
tmp=$(mktemp -d)
# The script's end is its last line alone. A bash that stops reading it before (macOS's, 3.2,
# at a line it cannot parse, under -e) leaves with this trap's status, which would be success.
finished=
trap 'rm -rf "$tmp"; [ -n "$finished" ] || exit 1' EXIT

# git as the series is written and applied: with nobody's own configuration (a diff algorithm,
# a signing key), and as one committer, so a series reads and applies the same from any clone.
plain() {
    GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1 \
        GIT_COMMITTER_NAME=iDroid GIT_COMMITTER_EMAIL=idroid@localhost git "$@"
}
# A patch without what follows a hunk's line numbers: the name of the function it is in, which
# depends on the git that wrote it (its diff drivers), not on the change.
hunks() { sed 's/^\(@@ -[0-9,]* +[0-9,]* @@\).*/\1/'; }
# has_patches DIR: succeeds if DIR contains at least one *.patch entry (including dotfiles/symlinks).
has_patches() {
    local f
    for f in "$1"/*.patch "$1"/.*.patch "$1"/.patch; do
        if [ -e "$f" ] || [ -L "$f" ]; then return 0; fi
    done
    return 1
}
# disk_patches DIR: sorted basenames of all *.patch entries in DIR (including dotfiles/symlinks).
disk_patches() {
    local f LC_ALL=C
    for f in "$1"/*.patch "$1"/.*.patch "$1"/.patch; do
        if [ -e "$f" ] || [ -L "$f" ]; then
            printf '%s\n' "${f##*/}"
        fi
    done | LC_ALL=C sort -u
}
# parse_series FILE: non-blank, non-#-comment lines from FILE (trimmed of outer spaces/tabs/CR).
parse_series() {
    awk '{
        sub(/\r$/, "")
        sub(/^[ \t]+/, "")
        sub(/[ \t]+$/, "")
        if ($0 == "" || substr($0, 1, 1) == "#") next
        print
    }' "$1"
}
# validate_series DIR LABEL OUT: checks DIR's series manifest and .patch files, writing the
# ordered patch filenames to OUT. Prints actionable errors to stderr when LABEL is non-empty.
validate_series() {
    local dir=$1 label=$2 out=$3 bad=0 entry dup orphan
    : > "$out"
    if [ ! -e "$dir/series" ] && [ ! -L "$dir/series" ]; then
        if has_patches "$dir"; then
            [ -z "$label" ] || echo "$label: gpu/patches/$label has .patch files without a series file (add series, or run scripts/gpu-sources.sh save from an existing working copy)" >&2
            return 1
        fi
        return 0
    fi
    if [ -L "$dir/series" ] || [ ! -f "$dir/series" ]; then
        [ -z "$label" ] || echo "$label: gpu/patches/$label/series must be a regular file" >&2
        return 1
    fi
    parse_series "$dir/series" > "$out" || return 1
    if [ ! -s "$out" ] && ! has_patches "$dir"; then
        [ -z "$label" ] || echo "$label: gpu/patches/$label/series is an empty series manifest (remove series or run scripts/gpu-sources.sh save)" >&2
        return 1
    fi
    while IFS= read -r entry || [ -n "$entry" ]; do
        if [ "x${entry#*/}" != "x$entry" ] || [ "x${entry#*\\}" != "x$entry" ] ||
            [ "x${entry#.}" != "x$entry" ] || [ "x${entry#-}" != "x$entry" ] ||
            [ "x${entry%.patch}" = "x$entry" ] || [ "$entry" = ".patch" ] ||
            printf '%s\n' "$entry" | LC_ALL=C grep -q '[[:space:][:cntrl:]]'; then
            [ -z "$label" ] || echo "$label: gpu/patches/$label/series has invalid patch entry: $entry" >&2
            bad=1
            continue
        fi
        if [ -L "$dir/$entry" ]; then
            [ -z "$label" ] || echo "$label: gpu/patches/$label/series entry must not be a symlink: $entry" >&2
            bad=1
        elif [ ! -f "$dir/$entry" ]; then
            [ -z "$label" ] || echo "$label: gpu/patches/$label/series lists missing patch: $entry" >&2
            bad=1
        fi
    done < "$out"
    LC_ALL=C sort "$out" | LC_ALL=C uniq -d > "$out.dups"
    while IFS= read -r dup || [ -n "$dup" ]; do
        [ -n "$dup" ] || continue
        [ -z "$label" ] || echo "$label: gpu/patches/$label/series lists duplicate patch: $dup" >&2
        bad=1
    done < "$out.dups"
    LC_ALL=C sort -u "$out" | LC_ALL=C tr '[:upper:]' '[:lower:]' | LC_ALL=C sort | LC_ALL=C uniq -d > "$out.cidups"
    while IFS= read -r dup || [ -n "$dup" ]; do
        [ -n "$dup" ] || continue
        [ -z "$label" ] || echo "$label: gpu/patches/$label/series has case-colliding patch entries: $dup" >&2
        bad=1
    done < "$out.cidups"
    disk_patches "$dir" > "$out.disk"
    LC_ALL=C sort -u "$out" > "$out.listed"
    LC_ALL=C comm -23 "$out.disk" "$out.listed" > "$out.orphans"
    while IFS= read -r orphan || [ -n "$orphan" ]; do
        [ -n "$orphan" ] || continue
        [ -z "$label" ] || echo "$label: gpu/patches/$label has orphan .patch file not listed in series: $orphan" >&2
        bad=1
    done < "$out.orphans"
    rm -f "$out.dups" "$out.cidups" "$out.disk" "$out.listed" "$out.orphans"
    return $bad
}
# same A B: the series of directory A matches that of B (exact ordered series manifest, no
# orphan .patch files, and identical patch hunks aside from function names).
same() {
    local a=$1 b=$2 f
    validate_series "$a" "" "$tmp/same-a" || return 1
    validate_series "$b" "" "$tmp/same-b" || return 1
    if [ -e "$a/series" ]; then
        [ -e "$b/series" ] || return 1
    else
        [ ! -e "$b/series" ] || return 1
    fi
    cmp -s "$tmp/same-a" "$tmp/same-b" || return 1
    while IFS= read -r f || [ -n "$f" ]; do
        [ -n "$f" ] || continue
        cmp -s <(hunks < "$a/$f") <(hunks < "$b/$f") || return 1
    done < "$tmp/same-a"
    return 0
}
# series DIR OUT: the working copy's commits past its base, a patch each with unnumbered
# <slug>.patch filenames and an ordered series manifest, into the new directory OUT. No
# commit's name, no git's version and no count in the subject, so a patch changes only
# where its commit does.
series() {
    local dir=$1 out=$2 raw=$2/.raw used=$2/.used f base slug cand lower n LC_ALL=C
    rm -rf "$out"
    mkdir -p "$out" "$raw"
    : > "$used"
    plain -C "$dir" format-patch -q --zero-commit --no-signature --full-index -N \
        -o "$raw" refs/idroid/base..HEAD || { rm -rf "$raw" "$used"; return 1; }
    for f in "$raw"/*.patch; do
        [ -e "$f" ] || continue
        base=${f##*/}
        slug=${base#[0-9][0-9][0-9][0-9]-}
        slug=${slug%.patch}
        while [ "x${slug#.}" != "x$slug" ] || [ "x${slug#-}" != "x$slug" ]; do
            slug=${slug#.}
            slug=${slug#-}
        done
        [ -n "$slug" ] || slug=patch
        if [ "x${slug#[0-9][0-9][0-9][0-9]-}" != "x$slug" ]; then
            slug="p-$slug"
        fi
        cand="$slug.patch"
        lower=$(printf '%s\n' "$cand" | LC_ALL=C tr '[:upper:]' '[:lower:]')
        n=2
        while grep -Fqx -- "$lower" "$used"; do
            cand="$slug-$n.patch"
            lower=$(printf '%s\n' "$cand" | LC_ALL=C tr '[:upper:]' '[:lower:]')
            n=$((n + 1))
        done
        printf '%s\n' "$lower" >> "$used"
        mv "$f" "$out/$cand" || { rm -rf "$raw" "$used"; return 1; }
        printf '%s\n' "$cand" >> "$out/series"
    done
    rm -rf "$raw" "$used"
}
# note NAME: what the commit of NAME's prepare step is called, which names the step's files as
# they are: a working copy prepared by other ones does not match.
note() {
    local p=$REPO/gpu/patches/$1 id
    [ -f "$p/prepare.sh" ] || return 0
    id=$(set -o pipefail && prepare_files "$p" | git hash-object --stdin) || return 1
    echo "iDroid: gpu/patches/$1/prepare.sh ($id)"
}
# prepare_files P: the contents of the files of directory P that are neither patches nor the
# series manifest, in one order everywhere. (A function of its own, and no case in it: the
# bash of macOS, 3.2, does not read a case inside a command substitution.)
prepare_files() {
    local f LC_ALL=C
    for f in "$1"/*; do
        if [ -f "$f" ] && [ "${f%.patch}" = "$f" ] && [ "${f##*/}" != series ]; then
            cat "$f" || return 1
        fi
    done
}
# pinned NAME DIR REV: the working copy's series starts after REV as NAME's prepare step leaves it.
pinned() {
    local base
    base=$(git -C "$2" rev-parse -q --verify refs/idroid/base) || return 1
    if [ -f "$REPO/gpu/patches/$1/prepare.sh" ]; then
        local want
        want=$(note "$1") || return 1
        [ "$(git -C "$2" rev-parse "$base^")" = "$3" ] &&
            [ "$(git -C "$2" log -1 --format=%s "$base")" = "$want" ]
    else
        [ "$base" = "$3" ]
    fi
}
# linear DIR: HEAD is the series' base or comes after it through commits of one parent each. A
# patch is a commit of one parent: git format-patch writes none for a merge, whose resolution a
# save would lose.
linear() {
    git -C "$1" merge-base --is-ancestor refs/idroid/base HEAD 2>/dev/null &&
        [ -z "$(git -C "$1" rev-list --merges refs/idroid/base..HEAD)" ]
}
# on_idroid DIR: the branch idroid is checked out, so HEAD is the tip a new apply moves.
on_idroid() { [ "$(git -C "$1" symbolic-ref -q --short HEAD)" = idroid ]; }
# clean DIR: nothing in the working copy that no commit holds.
clean() { [ -z "$(git -C "$1" status --porcelain)" ]; }
# apply NAME DIR REV: the branch idroid at REV, prepared, with a commit for each patch. Where a
# patch does not apply, git am stops there with the working copy as it is, and this fails. (Its
# callers test it, so the shell's -e does not end it at a step that fails: each step says so.)
apply() {
    local name=$1 dir=$2 rev=$3 p=$REPO/gpu/patches/$1 entry
    local patches=()
    if ! validate_series "$p" "$name" "$tmp/apply-series"; then
        return 1
    fi
    while IFS= read -r entry || [ -n "$entry" ]; do
        [ -n "$entry" ] || continue
        patches+=("$p/$entry")
    done < "$tmp/apply-series"
    git -C "$dir" cat-file -e "$rev^{commit}" 2>/dev/null ||
        git -C "$dir" fetch -q --depth 1 origin "$rev" || return 1
    git -C "$dir" checkout -q -B idroid "$rev" || return 1
    if [ -f "$dir/.gitmodules" ]; then
        git -C "$dir" submodule update -q --init --depth 1 || return 1
    fi
    if [ -f "$p/prepare.sh" ]; then
        local said
        said=$(note "$name") || return 1
        (cd "$dir" && bash "$p/prepare.sh") > /dev/null || return 1
        git -C "$dir" add -A || return 1
        GIT_AUTHOR_NAME=iDroid GIT_AUTHOR_EMAIL=idroid@localhost \
            GIT_AUTHOR_DATE=2000-01-01T00:00:00Z GIT_COMMITTER_DATE=2000-01-01T00:00:00Z \
            plain -C "$dir" commit -q --allow-empty -m "$said" || return 1
    fi
    git -C "$dir" update-ref refs/idroid/base HEAD || return 1
    if [ "${#patches[@]}" -gt 0 ]; then
        # Three-way, from the blobs the patches name: a patch whose lines moved still applies,
        # and one that does not leaves its conflict in the files.
        if ! plain -C "$dir" am -q -3 --keep-cr --committer-date-is-author-date \
            --whitespace=nowarn -- "${patches[@]}"; then
            echo "$name: a patch of gpu/patches/$name does not apply to ${rev:0:7} (above). In $dir:"
            if [ -n "$(git -C "$dir" diff --name-only --diff-filter=U)" ]; then
                echo "  resolve it and git am --continue, until the series is through; then gpu-sources.sh save"
            else
                # No three-way merge, so no conflict in the files: the files the patch names as
                # the ones it was written against are not here (a clone made at this commit has
                # this commit's alone), or the patch was edited by hand and names none that exist.
                echo "  git could not merge it three-way: the files it was written against are not in this"
                echo "  clone (or the patch was edited by hand). git am --abort, then either fetch the commit"
                echo "  the patches were against (git fetch --depth 1 origin <the pin before>) and run this"
                echo "  again, or do this in a working copy that had the patches applied before the pin changed"
            fi
            return 1
        fi
    fi
    # The commits must read as the patches they were made from. They do not where git am left
    # one out whose change the pinned commit holds already (upstream took it), or where a patch
    # was written by hand: the working copy is then what a save makes gpu/patches.
    rm -rf "$tmp/applied"
    series "$dir" "$tmp/applied" || return 1
    if ! same "$tmp/applied" "$p"; then
        git -C "$dir" update-ref -d refs/idroid/applied
        echo "$name: gpu/patches/$name applied to ${rev:0:7} does not read as it is written (the commit"
        echo "  holds a patch already, or one was edited by hand): gpu-sources.sh save writes it as applied"
        return 1
    fi
    git -C "$dir" update-ref refs/idroid/applied HEAD
}

while read -r name url rev; do
    dir=$GPU_SRC/$name
    p=$REPO/gpu/patches/$name
    if [ $# -gt 0 ] && ! echo " $* " | grep -q " $name "; then continue; fi
    if [ -n "$save" ]; then
        [ -d "$p" ] || continue
        if [ -d "$dir/.git/rebase-apply" ] || [ -d "$dir/.git/rebase-merge" ]; then
            echo "$name: $dir is in the middle of a git am or rebase: finish it, then save"
            status=1
        elif ! pinned "$name" "$dir" "$rev"; then
            echo "$name: $dir is not a working copy of ${rev:0:7} made by gpu-sources.sh: nothing saved"
            status=1
        elif ! linear "$dir"; then
            echo "$name: $dir is not a line of commits after refs/idroid/base (a merge, or HEAD elsewhere):"
            echo "  nothing saved. Make it one (git rebase refs/idroid/base, keeping a merge's resolution)"
            status=1
        elif ! clean "$dir"; then
            echo "$name: $dir has changes no commit holds: commit them (a patch is a commit), then save"
            git -C "$dir" status --short | head -20
            status=1
        else
            series "$dir" "$tmp/$name"
            # A patch that reads as it did stays as it was written, whichever git writes it now.
            for f in "$p"/*.patch "$p"/.*.patch "$p"/.patch; do
                [ -e "$f" ] || [ -L "$f" ] || continue
                new=$tmp/$name/${f##*/}
                if [ -f "$f" ] && [ ! -L "$f" ] && [ -e "$new" ] && cmp -s <(hunks < "$new") <(hunks < "$f"); then
                    cp "$f" "$new"
                fi
                rm -f "$f"
            done
            # Keep an existing LF series file (preserving comments/blank lines) when it already
            # lists the exact same ordered patches.
            keep_series=
            if [ -f "$p/series" ] && [ ! -L "$p/series" ] && [ -f "$tmp/$name/series" ] &&
                ! awk '/\r/ { found = 1; exit } END { exit !found }' "$p/series" &&
                cmp -s <(parse_series "$p/series") "$tmp/$name/series"; then
                keep_series=1
            fi
            if [ -z "$keep_series" ]; then
                rm -f "$p/series"
            fi
            count=0
            if [ -f "$tmp/$name/series" ]; then
                for f in "$tmp/$name"/*.patch; do
                    [ -e "$f" ] || continue
                    cp "$f" "$p/"
                    count=$((count + 1))
                done
                if [ -z "$keep_series" ]; then
                    cp "$tmp/$name/series" "$p/series"
                fi
            fi
            git -C "$dir" update-ref refs/idroid/applied HEAD
            echo "$name: $count patches saved to gpu/patches/$name"
        fi
        continue
    fi
    if [ ! -d "$dir/.git" ]; then
        if [ -d "$p" ] && ! validate_series "$p" "$name" "$tmp/pre-series"; then
            status=1
            continue
        fi
        mkdir -p "$dir"
        git -C "$dir" init -q
        git -C "$dir" remote add origin "$url"
        git -C "$dir" fetch -q --depth 1 origin "$rev"
        if [ -d "$p" ]; then
            if apply "$name" "$dir" "$rev"; then
                echo "$name: $rev with gpu/patches/$name, in $dir"
            else
                status=1
            fi
        else
            git -C "$dir" checkout -q --detach FETCH_HEAD
            if [ -f "$dir/.gitmodules" ]; then git -C "$dir" submodule update -q --init --depth 1; fi
            echo "$name: $rev, in $dir"
        fi
        continue
    fi
    if [ ! -d "$p" ]; then
        # Submodules an earlier run left out (their fetch failed after the parent's): fetched now;
        # at their commits already, nothing is fetched.
        if [ "$(git -C "$dir" rev-parse HEAD)" = "$rev" ] && [ -f "$dir/.gitmodules" ]; then
            git -C "$dir" submodule update -q --init --depth 1 || status=1
        fi
        if [ "$(git -C "$dir" rev-parse HEAD)" != "$rev" ]; then
            echo "$name: $dir is at $(git -C "$dir" rev-parse --short HEAD), not at ${rev:0:7}"
            status=1
        elif git -C "$dir" diff --quiet; then
            echo "$name: at its commit"
        else
            echo "$name: $dir has changes, which no patch holds"
            status=1
        fi
        continue
    fi
    if [ -d "$dir/.git/rebase-apply" ] || [ -d "$dir/.git/rebase-merge" ]; then
        echo "$name: $dir is in the middle of a git am or rebase: finish it, then gpu-sources.sh save"
        status=1
        continue
    fi
    if ! git -C "$dir" rev-parse -q --verify refs/idroid/base > /dev/null; then
        # Not a working copy of the series yet (a clone of the pin alone, or one made when the
        # changes were one patch, kept as changes no commit held).
        tip=$(git -C "$dir" rev-parse -q --verify refs/heads/idroid || true)
        if ! clean "$dir"; then
            echo "$name: $dir has changes no commit holds and is no working copy of the series:"
            echo "  put them aside (git stash -u) or remove the directory, and run this again"
            status=1
        elif [ "$(git -C "$dir" rev-parse HEAD)" != "$rev" ] || { [ -n "$tip" ] && [ "$tip" != "$rev" ]; }; then
            # Commits of somebody's own, which a new branch idroid at the pin would leave to the reflog.
            echo "$name: $dir is no working copy of the series, and HEAD or its branch idroid is not at"
            echo "  ${rev:0:7}: it may hold commits of its own. Keep them elsewhere (git branch NAME), check out"
            echo "  $rev and delete the branch idroid, or remove the directory, and run this again"
            status=1
        else
            if apply "$name" "$dir" "$rev"; then
                echo "$name: $rev with gpu/patches/$name, in $dir"
            else
                status=1
            fi
        fi
        continue
    fi
    series "$dir" "$tmp/$name"
    if pinned "$name" "$dir" "$rev" && linear "$dir" && clean "$dir" && same "$tmp/$name" "$p"; then
        echo "$name: matches gpu/patches/$name"
    elif clean "$dir" && on_idroid "$dir" && { [ "$(git -C "$dir" rev-parse HEAD)" = "$(git -C "$dir" rev-parse -q --verify refs/idroid/applied)" ] ||
        [ "$(git -C "$dir" rev-parse HEAD)" = "$(git -C "$dir" rev-parse refs/idroid/base)" ]; }; then
        # As the patches left it, and they or the pin are others now, or with no commit past its
        # base (a git am given up): nothing of its own to lose.
        if apply "$name" "$dir" "$rev"; then
            echo "$name: gpu/patches/$name applied anew to ${rev:0:7}, in $dir"
        else
            status=1
        fi
    else
        echo "$name: $dir differs from gpu/patches/$name (gpu-sources.sh save writes its commits there):"
        pinned "$name" "$dir" "$rev" || echo "  its series does not start at ${rev:0:7} as prepared"
        clean "$dir" || echo "  it has changes no commit holds"
        linear "$dir" || echo "  it is not a line of commits after refs/idroid/base (a merge, or HEAD elsewhere)"
        on_idroid "$dir" || echo "  the branch idroid is not the one checked out"
        if validate_series "$p" "$name" "$tmp/$name.have"; then
            : > "$tmp/$name.want"
            if [ -f "$tmp/$name/series" ]; then
                cp "$tmp/$name/series" "$tmp/$name.want"
            fi
            if ! cmp -s "$tmp/$name.want" "$tmp/$name.have"; then
                echo "  series differs:"
                diff "$tmp/$name.want" "$tmp/$name.have" | sed -n 's/^</    only there:/p; s/^>/    only in gpu\/patches:/p' || true
            elif [ -e "$tmp/$name/series" ] && [ ! -e "$p/series" ]; then
                echo "  only there: series"
            elif [ ! -e "$tmp/$name/series" ] && [ -e "$p/series" ]; then
                echo "  only in gpu/patches: series"
            fi
        fi
        for f in "$tmp/$name"/*.patch; do
            [ -e "$f" ] && [ -f "$p/${f##*/}" ] && [ ! -L "$p/${f##*/}" ] || continue
            cmp -s <(hunks < "$f") <(hunks < "$p/${f##*/}") || echo "  differs: ${f##*/}"
        done
        status=1
    fi
done <<< "$SOURCES"
finished=1
exit $status
