#!/usr/bin/env bash
# 自动同步上游 UniXNU/UniXNU-sheng 的 main 分支到本多系统维护分支，
# 在推送前校验 local-patches 针对 ShengUfs 与 uefi-sheng 的补丁兼容性，
# 并在合入新提交后按需自动触发 macOS (16k, 12gb, init_data=false) 保留数据种子打包。
set -euo pipefail

UPSTREAM_REPO="${UPSTREAM_REPO:-UniXNU/UniXNU-sheng}"
FORK_REPO="${GITHUB_REPOSITORY:-wt-5783/UniXNU-sheng}"
HAS_SYNC_TOKEN="${HAS_SYNC_TOKEN:-false}"
DISPATCH_PACKAGE="${DISPATCH_PACKAGE:-true}"
FORCE_BUILD="${FORCE_BUILD:-false}"
DRY_RUN="${DRY_RUN:-false}"

REPO_ROOT="$(git rev-parse --show-toplevel)"
cd "$REPO_ROOT"

verify_multiboot_patches() {
  echo "==> 校验多系统补丁 (ShengUfs & uefi-sheng)"
  local tmpdir
  tmpdir="$(mktemp -d)"
  trap 'rm -rf "$tmpdir"' RETURN

  # 1. 校验 drivers/ShengUfs 补丁（读取 index 中已合并的提交）
  local ufs_sha
  ufs_sha="$(git ls-files --stage drivers/ShengUfs | awk '{print $2}')"
  [ -n "$ufs_sha" ] || { echo "::error::无法解析 drivers/ShengUfs submodule 提交"; return 1; }
  git init -q "$tmpdir/ShengUfs"
  git -C "$tmpdir/ShengUfs" fetch -q --depth 1 https://github.com/UniXNU/ShengUfs.git "$ufs_sha"
  git -C "$tmpdir/ShengUfs" checkout -q FETCH_HEAD
  git -C "$tmpdir/ShengUfs" apply --check "$REPO_ROOT/local-patches/shengufs-macos-and-share.patch"
  echo "  ✔ shengufs-macos-and-share.patch 兼容 ShengUfs@${ufs_sha:0:10}"

  # 2. 校验 package.yml 固定的 uefi-sheng 提交补丁
  local uefi_sha
  uefi_sha="$(python3 - "$REPO_ROOT/.github/workflows/package.yml" <<'PY'
import re, sys
text = open(sys.argv[1], encoding="utf-8").read()
m = re.search(r"repository:\s*UniXNU/uefi-sheng\s*\n\s*ref:\s*([0-9a-fA-F]{7,40})", text)
if not m:
    raise SystemExit("无法从 package.yml 解析 UniXNU/uefi-sheng ref")
print(m.group(1))
PY
)"
  git init -q "$tmpdir/uefi-sheng"
  git -C "$tmpdir/uefi-sheng" fetch -q --depth 1 https://github.com/UniXNU/uefi-sheng.git "$uefi_sha"
  git -C "$tmpdir/uefi-sheng" checkout -q FETCH_HEAD
  git -C "$tmpdir/uefi-sheng" apply --check "$REPO_ROOT/local-patches/uefi-sheng-ufs.patch"
  echo "  ✔ uefi-sheng-ufs.patch 兼容 uefi-sheng@${uefi_sha:0:10}"
}

echo "==> [1/3] 拉取上游 ${UPSTREAM_REPO}:main"
UPSTREAM_URL="https://github.com/${UPSTREAM_REPO}.git"
if git remote get-url upstream >/dev/null 2>&1; then
  git remote set-url upstream "$UPSTREAM_URL"
else
  git remote add upstream "$UPSTREAM_URL"
fi
git fetch --no-tags --no-recurse-submodules upstream main
sha="$(git rev-parse upstream/main)"
short="${sha:0:10}"

MERGED=false
echo "==> [2/3] 检查并合并上游 ${short}"
if git merge-base --is-ancestor "$sha" HEAD; then
  echo "  ✔ main 已包含上游最新提交 ${short}。"
else
  base="$(git merge-base HEAD "$sha")"
  if ! git diff --quiet "$base" "$sha" -- .github/workflows && [ "$HAS_SYNC_TOKEN" != "true" ]; then
    changed_list="$(git diff --name-only "$base" "$sha" -- .github/workflows | tr '\n' ' ')"
    echo "::error::上游修改了 .github/workflows/* (${changed_list}) 且未配置 SYNC_TOKEN，请配置带 repo+workflow 权限的 SYNC_TOKEN 或手动合并：https://github.com/${UPSTREAM_REPO}/compare/${base}...${sha}"
    if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
      {
        echo "### Upstream Sync Blocked"
        echo "- Upstream \`${short}\` changed \`.github/workflows/*\` (${changed_list}) without \`SYNC_TOKEN\`."
        echo "- Review: https://github.com/${UPSTREAM_REPO}/compare/${base}...${sha}"
      } >> "$GITHUB_STEP_SUMMARY"
    fi
    exit 1
  fi

  if ! git merge --no-ff --no-commit "$sha"; then
    conflicts="$(git diff --name-only --diff-filter=U || true)"
    git merge --abort || true
    echo "::error::合并上游 ${short} 发生冲突：${conflicts}"
    exit 1
  fi

  if ! verify_multiboot_patches; then
    git merge --abort || true
    echo "::error::多系统 local-patches 与上游 ${short} 不兼容，已中止合并。"
    exit 1
  fi

  if [ "$DRY_RUN" = "true" ]; then
    git merge --abort || true
    echo "  [DRY_RUN] 合并与补丁校验通过，未提交推送。"
    exit 0
  fi

  git commit -m "chore(sync): merge upstream ${UPSTREAM_REPO} at ${short}"
  git push origin HEAD:refs/heads/main
  MERGED=true
  echo "  ✔ 已合入并推送上游 ${short}。"
fi

# 即使无新提交，也做一次补丁健康检查
if [ "$MERGED" != "true" ]; then
  verify_multiboot_patches
fi

echo "==> [3/3] 按需触发 macOS (16k, 12gb, init_data=false) 打包"
if [ "$DRY_RUN" = "true" ]; then
  echo "  [DRY_RUN] 跳过触发 package.yml。"
  exit 0
fi

if { [ "$MERGED" = "true" ] && [ "$DISPATCH_PACKAGE" = "true" ]; } || [ "$FORCE_BUILD" = "true" ]; then
  running="$(gh api "repos/${FORK_REPO}/actions/workflows/package.yml/runs?branch=main&per_page=20" \
    --jq '[.workflow_runs[] | select(.status != "completed")] | length')"
  if (( running )); then
    echo "  ℹ️  已有进行中的 package.yml 构建，本次不重复触发。"
  else
    gh workflow run package.yml -R "$FORK_REPO" --ref main \
      -f os=macos -f page_size=16k -f ram=12gb -f init_data=false
    echo "  ✔ 已触发 package.yml (macos / 16k / 12gb / init_data=false)。"
  fi
else
  echo "  ✔ 无上游新提交，无需重新打包。"
fi

if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
  {
    echo "### UniXNU-sheng Upstream Sync Summary"
    echo "- **Upstream**: \`${UPSTREAM_REPO}:main\` (\`${short}\`)"
    echo "- **Merged**: \`${MERGED}\`"
    echo "- **Multiboot patches**: verified OK"
  } >> "$GITHUB_STEP_SUMMARY"
fi
