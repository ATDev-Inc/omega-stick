#!/usr/bin/env bash
# Prints the commit a release tag points at: tag_commit.sh TAG
# Needs GH_TOKEN and GITHUB_REPOSITORY in the environment. Used by the
# deploy-site action for the release being deployed and for the previous one.
set -eu
tag="$1"
ref="$(gh api "repos/${GITHUB_REPOSITORY}/git/ref/tags/${tag}" --jq '.object.type + " " + .object.sha')"
type="${ref%% *}"
sha="${ref##* }"
# An annotated tag points at a tag object; follow it to the commit, through up
# to 5 nested tag objects. The same loop is in
# .github/workflows/release_publish.yml ("Check no other tag is in the way"):
# keep the two identical, so a tag that passes the check before publication
# also resolves here.
for _ in 1 2 3 4 5; do
  [ "${type}" = "tag" ] || break
  ref="$(gh api "repos/${GITHUB_REPOSITORY}/git/tags/${sha}" --jq '.object.type + " " + .object.sha')"
  type="${ref%% *}"
  sha="${ref##* }"
done
if [ "${type}" != "commit" ]; then
  echo "Tag ${tag} does not resolve to a commit through 5 or fewer annotated tags (found ${type})." >&2
  exit 1
fi
echo "${sha}"
