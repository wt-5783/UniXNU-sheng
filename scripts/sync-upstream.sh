#!/usr/bin/env bash
# 自动同步上游 UniXNU/UniXNU-sheng 的 main 分支到本多系统维护分支，
# 在推送前校验 local-patches 针对 ShengUfs 与 uefi-sheng 的补丁兼容性，
# 并在合入新提交后按需自动触发 macOS (16k, 12gb, init_data=false) 保留数据种子打包。
set -euo pipefail

UPSTREAM_REPO="${UPSTREAM_REPO:-UniXNU/UniXNU-sheng}"
FORK_REPO="${GITHUB_REPOSITORY:-wt-5783/UniXNU-sheng}"
HAS_SYNC_TOKEN="${HAS_SYNC_TOKEN:-false}"
EVENT_NAME="${EVENT_NAME:-}"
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

  # 2. 校验固定 uefi-sheng 提交补丁（优先读取 configs/companion-pins.toml，兼容旧版 package.yml）
  local uefi_sha
  uefi_sha="$(python3 - "$REPO_ROOT/configs/companion-pins.toml" "$REPO_ROOT/.github/workflows/package.yml" <<'PY'
import pathlib, re, sys

pins_path = pathlib.Path(sys.argv[1])
pkg_path = pathlib.Path(sys.argv[2])

sha = ""
if pins_path.is_file():
    text = pins_path.read_text(encoding="utf-8")
    try:
        import tomllib
        sha = tomllib.loads(text)["companion"]["uefi"]["commit"]
    except ModuleNotFoundError:
        sec = None
        for raw in text.splitlines():
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            m = re.match(r"^\[companion\.([a-z0-9_]+)\]$", line)
            if m:
                sec = m.group(1)
                continue
            m = re.match(r'^commit\s*=\s*"([0-9a-fA-F]{7,40})"$', line)
            if sec == "uefi" and m:
                sha = m.group(1)
                break
    except (KeyError, TypeError) as exc:
        raise SystemExit(f"无法从 configs/companion-pins.toml 解析 companion.uefi.commit: {exc}")

if not sha and pkg_path.is_file():
    text = pkg_path.read_text(encoding="utf-8")
    m = re.search(r"repository:\s*UniXNU/uefi-sheng\s*\n\s*ref:\s*([0-9a-fA-F]{7,40})", text)
    if m:
        sha = m.group(1)

if not re.fullmatch(r"[0-9a-fA-F]{7,40}", sha):
    raise SystemExit("无法从 configs/companion-pins.toml 或 package.yml 解析 UniXNU/uefi-sheng ref")
print(sha)
PY
)"
  git init -q "$tmpdir/uefi-sheng"
  git -C "$tmpdir/uefi-sheng" fetch -q --depth 1 https://github.com/UniXNU/uefi-sheng.git "$uefi_sha"
  git -C "$tmpdir/uefi-sheng" checkout -q FETCH_HEAD
  git -C "$tmpdir/uefi-sheng" apply --check "$REPO_ROOT/local-patches/uefi-sheng-ufs.patch"
  echo "  ✔ uefi-sheng-ufs.patch 兼容 uefi-sheng@${uefi_sha:0:10}"

  # 3. 校验上游伴随仓库 pin 与工作流一致性（若脚本存在）
  if [ -f "$REPO_ROOT/scripts/check-companion-pins.py" ]; then
    python3 "$REPO_ROOT/scripts/check-companion-pins.py"
  fi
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
  if [ "$DRY_RUN" != "true" ] && ! git diff --quiet "$base" "$sha" -- .github/workflows && [ "$HAS_SYNC_TOKEN" != "true" ]; then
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
    # 自动处理已知的 board.toml kernel_args 冲突：仅当冲突块中我方相对 base 仅改了 uefi-watchdog=1 -> 0 时，
    # 采纳上游新增参数与注释并保留 uefi-watchdog=0，绝不盲目覆盖其他冲突。
    if git diff --name-only --diff-filter=U | grep -Fxq "board.toml"; then
      if python3 - "$REPO_ROOT/board.toml" "$base" <<'PY'
import re, subprocess, sys
try:
    import tomllib
except ModuleNotFoundError:
    tomllib = None

path, base = sys.argv[1], sys.argv[2]
text = open(path, encoding="utf-8").read()
base_text = subprocess.check_output(["git", "show", f"{base}:board.toml"], text=True)

base_kargs = [
    l for l in base_text.splitlines()
    if l.startswith('"kernel_args" = ') and '"uefi-watchdog=1"' in l
]
if len(base_kargs) != 1:
    sys.exit(1)
expected_ours = base_kargs[0].replace('"uefi-watchdog=1"', '"uefi-watchdog=0"')

pat = re.compile(r"<<<<<<< [^\n]*\n(.*?)\n=======\n(.*?)\n>>>>>>> [^\n]*", re.S)
matches = list(pat.finditer(text))
if not matches:
    sys.exit(1)

def resolve_block(m):
    ours = m.group(1)
    theirs = m.group(2)
    # 仅允许 ours 是单行 kernel_args（且严格等于 base 替换 uefi-watchdog=0 后的结果），
    # 且 theirs 含上游新注释/新 kernel_args（其中含 uefi-watchdog=1）。
    if ours.strip() != expected_ours:
        raise ValueError("ours block differs from known uefi-watchdog=0 override")
    t_lines = theirs.splitlines()
    k_idx = [i for i, l in enumerate(t_lines) if l.startswith('"kernel_args" = ')]
    if len(k_idx) != 1 or '"uefi-watchdog=1"' not in t_lines[k_idx[0]]:
        raise ValueError("theirs block missing expected kernel_args with uefi-watchdog=1")
    t_lines[k_idx[0]] = t_lines[k_idx[0]].replace('"uefi-watchdog=1"', '"uefi-watchdog=0"')
    return "\n".join(t_lines)

try:
    resolved = pat.sub(resolve_block, text)
except ValueError as exc:
    print(f"board.toml conflict not auto-resolvable: {exc}", file=sys.stderr)
    sys.exit(1)

if "<<<<<<<" in resolved or "=======" in resolved or ">>>>>>>" in resolved:
    sys.exit(1)
if tomllib is not None:
    tomllib.loads(resolved)
with open(path, "w", encoding="utf-8") as f:
    f.write(resolved)
print("  ✔ 已自动解决 board.toml kernel_args 冲突（合并上游新参数并保留 uefi-watchdog=0）。")
PY
      then
        git add board.toml
      fi
    fi

    conflicts="$(git diff --name-only --diff-filter=U || true)"
    if [ -n "$conflicts" ]; then
      git merge --abort || true
      echo "::error::合并上游 ${short} 发生冲突：${conflicts}"
      exit 1
    fi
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
    if [ "$FORCE_BUILD" != "true" ]; then
      REPO="$FORK_REPO" DOWNSTREAM_WF="package.yml" SYNC_WF="sync-upstream.yml" \
        CUR_HEAD="$(git rev-parse HEAD)" MAX_HEAD_FAILS=2 MAX_CONSECUTIVE_FAILS=2 \
        EVENT_NAME="$EVENT_NAME" python3 - <<'PY'
import json, os, subprocess, sys

repo = os.environ["REPO"]
downstream_wf = os.environ["DOWNSTREAM_WF"]
sync_wf = os.environ["SYNC_WF"]
cur_head = os.environ["CUR_HEAD"]
max_head_fails = int(os.environ["MAX_HEAD_FAILS"])
max_consecutive_fails = int(os.environ["MAX_CONSECUTIVE_FAILS"])
event_name = os.environ.get("EVENT_NAME", "")
summary_path = os.environ.get("GITHUB_STEP_SUMMARY")

log_out = subprocess.check_output(
    ["git", "log", "--first-parent", "-n", "20", "--format=%H\t%an"], text=True
)
valid_shas = set()
found_human = False
for line in log_out.splitlines():
    if not line.strip():
        continue
    c_sha, author = line.split("\t", 1)
    valid_shas.add(c_sha)
    if author != "github-actions[bot]" and not author.endswith("[bot]"):
        found_human = True
        break

runs = json.loads(
    subprocess.check_output(
        ["gh", "api", f"repos/{repo}/actions/workflows/{downstream_wf}/runs?branch=main&per_page=20"],
        text=True,
    )
).get("workflow_runs", [])

fails_on_head = 0
consecutive_fails = 0
head_streak_open = True
for r in runs:
    if r.get("status") != "completed":
        continue
    r_sha = r.get("head_sha")
    if found_human and r_sha not in valid_shas:
        break
    conc = r.get("conclusion")
    if conc == "success":
        break
    if conc in ("cancelled", "skipped", "neutral", None):
        continue
    if conc in ("failure", "timed_out", "startup_failure"):
        consecutive_fails += 1
        if r_sha == cur_head and head_streak_open:
            fails_on_head += 1
        else:
            head_streak_open = False

if fails_on_head >= max_head_fails or consecutive_fails >= max_consecutive_fails:
    if event_name == "schedule":
        subprocess.check_call(
            ["gh", "api", "-X", "PUT", f"repos/{repo}/actions/workflows/{sync_wf}/disable"]
        )
        msg = (
            f"Downstream {downstream_wf} hit circuit breaker "
            f"(same-commit failures: {fails_on_head}/{max_head_fails}, "
            f"consecutive failures: {consecutive_fails}/{max_consecutive_fails}). "
            f"Refusing to dispatch another build and automatically disabled {sync_wf}."
        )
        print(f"::error::{msg}")
        if summary_path:
            with open(summary_path, "a", encoding="utf-8") as f:
                f.write(
                    f"### ⛔ 下游构建连续失败，已熔断暂停自动同步\n"
                    f"- `{downstream_wf}` 近期失败统计：同提交连续失败 **{fails_on_head}/{max_head_fails}**，累计连续失败 **{consecutive_fails}/{max_consecutive_fails}**。\n"
                    f"- 为避免重复浪费 CI 资源与邮件刷屏，已拒绝继续触发打包并自动禁用 `{sync_wf}`。\n"
                    f"- 修复问题后，推送修复提交（自动清零计数）或手动成功运行一次 `{downstream_wf}`（亦可在 `Sync Upstream` 中勾选 `force_build` 强制触发一次），然后恢复定时同步：\n"
                    f"```bash\ngh workflow enable {sync_wf} -R {repo}\n```\n"
                )
    else:
        msg = (
            f"Downstream {downstream_wf} hit circuit breaker "
            f"(same-commit failures: {fails_on_head}/{max_head_fails}, "
            f"consecutive failures: {consecutive_fails}/{max_consecutive_fails}). "
            f"Refusing to dispatch. Push a fix commit or re-run with force_build=true."
        )
        print(f"::error::{msg}")
        if summary_path:
            with open(summary_path, "a", encoding="utf-8") as f:
                f.write(
                    f"### ⛔ 下游构建连续失败，本次拦截派发\n"
                    f"- `{downstream_wf}` 同提交失败 **{fails_on_head}/{max_head_fails}**，累计连续失败 **{consecutive_fails}/{max_consecutive_fails}**。\n"
                    f"- 手动触发不会禁用 `{sync_wf}`；如已修复外部问题，请勾选 `force_build=true` 重试，或直接推送修复提交。\n"
                )
    sys.exit(1)

print(
    f"Downstream {downstream_wf} circuit breaker OK "
    f"(same-commit: {fails_on_head}/{max_head_fails}, consecutive: {consecutive_fails}/{max_consecutive_fails})."
)
PY
    else
      echo "  ⚠️ 已手动勾选 force_build=true，跳过下游失败熔断拦截。"
    fi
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
