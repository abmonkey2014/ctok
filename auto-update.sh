#!/bin/bash
# Fast-forward ~/.ctok to upstream and redeploy when it changed.
# Runs from launchd (com.ctok.autoupdate); safe to run by hand.
set -u
cd "$HOME/.ctok" || exit 0

# never auto-update with uncommitted work in the tree
git diff --quiet && git diff --cached --quiet || exit 0

git fetch origin --quiet 2>/dev/null || exit 0
upstream=$(git rev-parse --abbrev-ref --symbolic-full-name '@{u}' 2>/dev/null) || upstream=origin/main
local=$(git rev-parse HEAD)
remote=$(git rev-parse "$upstream" 2>/dev/null) || exit 0
[ "$local" = "$remote" ] && exit 0

git merge --ff-only "$upstream" --quiet 2>/dev/null || exit 0
make >/dev/null 2>&1 || exit 0
make install >/dev/null 2>&1 || exit 0
"$HOME/.claude-pool/bin/ctok" refresh >/dev/null 2>&1 || true
