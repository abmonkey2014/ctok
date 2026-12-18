#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")"

if [[ $# -lt 1 ]]; then
  echo "Usage: ./release.sh vX.Y.Z [commit-message]"
  exit 1
fi

VERSION="$1"
MSG="${2:-release $VERSION}"

if [[ ! "$VERSION" =~ ^v[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  echo "Error: version must match vX.Y.Z (got: $VERSION)"
  exit 1
fi

echo "==> Verifying zero-warning build..."
make clean
make CFLAGS="-O2 -Wall -Wextra -Werror -std=gnu11 -D_DARWIN_C_SOURCE -fPIC"

PREV_TAG=$(git describe --tags --abbrev=0 2>/dev/null || echo "")
echo "==> Commits in $VERSION:"
if [[ -n "$PREV_TAG" ]]; then
  git log "${PREV_TAG}..HEAD" --oneline
else
  git log -n 20 --oneline
fi

if [[ -n "$(git status --porcelain)" ]]; then
  git add -A
  git commit -m "$MSG"
fi

git tag -a "$VERSION" -m "Release $VERSION"
git push origin HEAD --tags
echo "==> Pushed $VERSION to GitHub. Release workflow triggered."
