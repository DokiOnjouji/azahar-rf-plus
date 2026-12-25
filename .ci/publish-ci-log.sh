#!/bin/bash
# Publishes the build logs of the current GitHub Actions run to the `ci-logs` branch of this
# repository, so that the result of a run can be read without access to the Actions API.
#
# Used by .github/workflows/ci-build-logs.yml. Takes the name of the stage that is being
# published as its only argument.
#
# Only the run whose commit is still the tip of the branch publishes (see below), so a run
# started before another commit was pushed leaves no log behind: touch this file (it is in the
# Linux workflow's path filter) to run the CI again on the current tip.

set -eu

STEP="${1:-unknown}"
LOG_DIR="${LOG_DIR:-/tmp/logs}"
# Each workflow publishes to its own branch, otherwise they would overwrite each other.
LOG_BRANCH="${CI_LOG_BRANCH:-ci-logs}"

: "${GITHUB_TOKEN:?GITHUB_TOKEN is required}"
: "${GITHUB_REPOSITORY:?GITHUB_REPOSITORY is required}"
: "${GITHUB_SHA:?GITHUB_SHA is required}"
: "${GITHUB_REF:?GITHUB_REF is required}"
: "${GITHUB_REF_NAME:?GITHUB_REF_NAME is required}"

echo "Publishing the CI log, stage: ${STEP}"

# Only the run of the newest commit of a branch publishes, so an older run cannot overwrite it.
tip=$(git ls-remote \
    "https://x-access-token:${GITHUB_TOKEN}@github.com/${GITHUB_REPOSITORY}.git" \
    "refs/heads/${GITHUB_REF_NAME}" | cut -f1)
if [ "${tip}" != "${GITHUB_SHA}" ]; then
    echo "${GITHUB_SHA} is not the tip of ${GITHUB_REF_NAME} anymore, not publishing"
    exit 0
fi

repo=/tmp/ci-logs-repo
rm -rf "${repo}"
git clone --depth 1 \
    "https://x-access-token:${GITHUB_TOKEN}@github.com/${GITHUB_REPOSITORY}.git" "${repo}"
cd "${repo}"
git checkout -B "${LOG_BRANCH}"
mkdir -p ci-logs

for log in "${LOG_DIR}"/*.log; do
    [ -e "${log}" ] || continue
    tail -n 3000 "${log}" > "ci-logs/$(basename "${log}")"
done

{
    echo "ref:  ${GITHUB_REF}"
    echo "sha:  ${GITHUB_SHA}"
    echo "step: ${STEP}"
    echo "date: $(date -u)"
} > ci-logs/status.txt

git config user.name "azahar-rf-plus ci"
git config user.email "ci@users.noreply.github.com"
git add -f ci-logs
git commit -m "CI log (${STEP}) for ${GITHUB_SHA}" || true
git push -f origin "${LOG_BRANCH}"
