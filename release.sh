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

if [[ -n "$(git status --porcelain)" ]]; then
  git add -A
  git commit -m "$MSG"
fi

echo "==> Verifying zero-warning build..."
make clean
make CFLAGS="-O2 -Wall -Wextra -Werror -std=gnu11 -D_DARWIN_C_SOURCE -fPIC"
# make clean deletes tracked dylibs that the build then rewrites; restore
# them so the release is tagged from a clean tree
git checkout -- . 2>/dev/null || true

PREV_TAG=$(git describe --tags --abbrev=0 2>/dev/null || echo "")
echo "==> Commits in $VERSION:"
if [[ -n "$PREV_TAG" ]]; then
  RANGE="${PREV_TAG}..HEAD"
  echo "    (since $PREV_TAG)"
else
  RANGE="HEAD"
fi
git log --reverse --format='commit %h%nAuthor: %an%nDate: %ad%n%n    %s%n%b' --date=short "$RANGE"

git tag -a "$VERSION" -m "Release $VERSION"
git push origin HEAD --tags
echo "==> Pushed $VERSION to GitHub. Release workflow triggered."
