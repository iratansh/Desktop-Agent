#!/usr/bin/env bash
# Sets up, checks, and tears down the Google Cloud project that desktop-agent uses.
#
#   infra/gcp.sh setup       dedicated project, billing linked, Vertex AI API enabled
#   infra/gcp.sh status      show what exists and whether your credentials work
#   infra/gcp.sh probe       one tiny real request to Vertex AI (no personal data)
#   infra/gcp.sh teardown    unlink billing and delete the project it created
#
# Environment:
#   DA_DRY_RUN=1            print every change instead of making it
#   DA_YES=1                skip the confirmation prompts
#   DA_PROJECT_ID=...       use this project id (setup) / target this project (teardown)
#   DA_BILLING_ACCOUNT=...  billing account id, if you have more than one open
#   DA_MODEL / DA_LOCATION  what `probe` calls (defaults: gemini-3.8-flash / global)
#
# Cost: Vertex AI usage is billed to the linked billing account. Google Cloud free-trial
# credits don't cover Vertex AI for sign-ups/upgrades on or after 2026-11-16, and Gemini
# on Vertex refuses free-trial billing accounts ("eligible paid billing account").
#
# Safety:
#   * Credentials are your own `gcloud` login (application-default). No service
#     accounts and no key files are created.
#   * setup never changes your gcloud default project or any project it didn't create.
#   * The project is labelled app=desktop-agent. teardown refuses to delete anything
#     without that label, and your gcloud default project.
#   * Deleted projects can be restored for 30 days: gcloud projects undelete ID

set -euo pipefail
cd "$(dirname "$0")/.."

STATE_FILE=".gcp-project"   # which project this checkout created (gitignored)
ENV_FILE=".env"
LABEL_KEY="app"
LABEL_VALUE="desktop-agent"
API="aiplatform.googleapis.com"
ADC_FILE="${CLOUDSDK_CONFIG:-$HOME/.config/gcloud}/application_default_credentials.json"
DRY_RUN="${DA_DRY_RUN:-0}"

say() { printf '%s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

# Anything that changes something goes through here, so DA_DRY_RUN=1 changes nothing.
run() {
  if [ "$DRY_RUN" = 1 ]; then printf '  [dry run] %s\n' "$*"; else "$@"; fi
}

confirm() { # confirm "question" [exact text the user must type]
  [ "$DRY_RUN" = 1 ] && return 0
  [ "${DA_YES:-0}" = 1 ] && return 0
  [ -t 0 ] || die "no terminal to ask you; re-run with DA_YES=1 to proceed"
  local answer
  if [ $# -ge 2 ]; then
    read -r -p "$1 Type '$2' to confirm: " answer
    [ "$answer" = "$2" ] || die "cancelled; nothing was changed"
  else
    read -r -p "$1 [y/N] " answer
    case "$answer" in y|Y|yes|YES) ;; *) die "cancelled; nothing was changed" ;; esac
  fi
}

need_gcloud() {
  command -v gcloud >/dev/null 2>&1 || die "gcloud is not installed (https://cloud.google.com/sdk/docs/install)"
  ACCOUNT="$(gcloud config get-value account 2>/dev/null || true)"
  [ -n "$ACCOUNT" ] || die "not logged in to gcloud; run: gcloud auth login"
}

# ---- the project this checkout owns ---------------------------------------------

recorded_project() { [ -s "$STATE_FILE" ] && tr -d '[:space:]' < "$STATE_FILE" || true; }

target_project() { # explicit > recorded
  local p="${DA_PROJECT_ID:-$(recorded_project)}"
  [ -n "$p" ] || die "no project recorded in $STATE_FILE (run setup first, or set DA_PROJECT_ID)"
  printf '%s' "$p"
}

project_exists()  { gcloud projects describe "$1" --format='value(projectId)' >/dev/null 2>&1; }
project_field()   { gcloud projects describe "$1" --format="value($2)" 2>/dev/null || true; }
billing_enabled() { [ "$(gcloud billing projects describe "$1" --format='value(billingEnabled)' 2>/dev/null || true)" = True ]; }
valid_project_id() { printf '%s' "$1" | grep -Eq '^[a-z][a-z0-9-]{4,28}[a-z0-9]$'; }

# ---- .env: change only the lines we own; values never reach `ps` ------------------

env_value() { # KEY -> its value in .env (empty if none)
  [ -f "$ENV_FILE" ] || return 0
  K="$1" awk -F= '$1==ENVIRON["K"] {sub(/^[^=]*=/, ""); print; exit}' "$ENV_FILE"
}

set_env_var() { # KEY VALUE
  local key="$1" value="$2" tmp old
  if [ "$DRY_RUN" = 1 ]; then say "  [dry run] set $key=$value in $ENV_FILE"; return; fi
  if [ ! -f "$ENV_FILE" ]; then
    if [ -f .env.example ]; then cp .env.example "$ENV_FILE"; else : > "$ENV_FILE"; fi
  fi
  tmp="$(mktemp)"
  old="$(env_value "$key")"
  if grep -Eq "^${key}=" "$ENV_FILE"; then
    [ -z "$old" ] || [ "$old" = "$value" ] || say "  note: replacing $key=$old in $ENV_FILE"
    K="$key" V="$value" awk -F= '$1==ENVIRON["K"] {print ENVIRON["K"] "=" ENVIRON["V"]; next} {print}' "$ENV_FILE" > "$tmp"
  else
    { cat "$ENV_FILE"; [ -z "$(tail -c1 "$ENV_FILE")" ] || echo; printf '%s=%s\n' "$key" "$value"; } > "$tmp"
  fi
  cat "$tmp" > "$ENV_FILE"; rm -f "$tmp"
}

unset_env_var_if() { # KEY VALUE: remove the line only if it still has exactly this value
  local key="$1" value="$2" tmp
  [ -f "$ENV_FILE" ] || return 0
  K="$key" V="$value" awk '$0==ENVIRON["K"] "=" ENVIRON["V"] {f=1} END {exit f ? 0 : 1}' "$ENV_FILE" || return 0
  if [ "$DRY_RUN" = 1 ]; then say "  [dry run] remove $key from $ENV_FILE"; return; fi
  tmp="$(mktemp)"
  K="$key" V="$value" awk '$0 != ENVIRON["K"] "=" ENVIRON["V"]' "$ENV_FILE" > "$tmp"
  cat "$tmp" > "$ENV_FILE"; rm -f "$tmp"
}

# ---- setup -----------------------------------------------------------------------

pick_billing_account() {
  if [ -n "${DA_BILLING_ACCOUNT:-}" ]; then printf '%s' "$DA_BILLING_ACCOUNT"; return; fi
  local accounts count
  accounts="$(gcloud billing accounts list --filter='open=true' --format='value(name.basename())' 2>/dev/null || true)"
  count="$(printf '%s' "$accounts" | grep -c . || true)"
  [ "$count" -ge 1 ] || die "no open billing account found; create one at https://console.cloud.google.com/billing"
  if [ "$count" -gt 1 ]; then
    gcloud billing accounts list --filter='open=true' >&2
    die "several billing accounts; choose one with DA_BILLING_ACCOUNT=<ACCOUNT_ID>"
  fi
  printf '%s' "$accounts"
}

cmd_setup() {
  need_gcloud
  local project billing existing=0
  project="${DA_PROJECT_ID:-$(recorded_project)}"
  [ -n "$project" ] || project="$(printf 'desktop-agent-%06x' $(( (RANDOM * RANDOM) % 16777216 )))"
  valid_project_id "$project" || die "'$project' is not a valid project id (6-30 chars: lowercase letters, digits, hyphens)"
  billing="$(pick_billing_account)"
  project_exists "$project" && existing=1

  say "Account:          $ACCOUNT"
  say "Project:          $project $([ $existing = 1 ] && echo '(already exists; will reuse)' || echo '(new)')"
  say "Billing account:  $billing  (Vertex AI usage is charged here)"
  say "Will:             create the project (if new), link billing, enable $API"
  say "Will NOT:         touch your other projects or change your gcloud default project"
  confirm "Go ahead?"

  if [ $existing = 0 ]; then
    run gcloud projects create "$project" --name="Desktop Agent" --labels="$LABEL_KEY=$LABEL_VALUE"
  else
    [ "$(project_field "$project" "labels.$LABEL_KEY")" = "$LABEL_VALUE" ] \
      || die "project $project exists but was not created by this tool (no $LABEL_KEY=$LABEL_VALUE label); refusing to adopt it"
  fi
  # Written before anything else can fail, so teardown can always find it.
  if [ "$DRY_RUN" = 1 ]; then say "  [dry run] record $project in $STATE_FILE"; else printf '%s\n' "$project" > "$STATE_FILE"; fi

  run gcloud billing projects link "$project" --billing-account="$billing"
  run gcloud services enable "$API" --project="$project"
  set_env_var GOOGLE_CLOUD_PROJECT "$project"

  say ""
  if [ -f "$ADC_FILE" ]; then
    say "Credentials: your existing application-default login will be used."
  else
    say "Credentials: none yet. Run this once (opens a browser):"
    say "    gcloud auth application-default login"
  fi
  say ""
  say "Next:"
  say "    make gcp-probe        # one tiny request to confirm Vertex AI works"
  say "    make run ARGS='--dry-run'"
  say "Tear it all down later with:  make gcp-teardown"
}

# ---- status / probe --------------------------------------------------------------

cmd_status() {
  need_gcloud
  local project; project="$(target_project)"
  say "Account:     $ACCOUNT"
  say "Project:     $project"
  if ! project_exists "$project"; then say "State:       does not exist (already torn down?)"; return 0; fi
  say "State:       $(project_field "$project" lifecycleState)"
  say "Label:       $LABEL_KEY=$(project_field "$project" "labels.$LABEL_KEY")"
  if billing_enabled "$project"; then say "Billing:     linked"; else say "Billing:     NOT linked (Vertex AI needs it; run setup)"; fi
  if gcloud services list --enabled --project="$project" --filter="config.name=$API" --format='value(config.name)' 2>/dev/null | grep -q .; then
    say "Vertex AI:   enabled"
  else
    say "Vertex AI:   NOT enabled"
  fi
  if [ -f "$ADC_FILE" ]; then say "Credentials: application-default login found"; else say "Credentials: none (run: gcloud auth application-default login)"; fi
  if gcloud auth application-default print-access-token >/dev/null 2>&1; then say "Token:       can be issued"; else say "Token:       CANNOT be issued (run: gcloud auth application-default login)"; fi
}

cmd_probe() {
  need_gcloud
  local project location model host token hdr reply code body
  project="$(target_project)"; location="${DA_LOCATION:-global}"; model="${DA_MODEL:-gemini-3.8-flash}"
  host="aiplatform.googleapis.com"; [ "$location" = global ] || host="$location-aiplatform.googleapis.com"
  token="$(gcloud auth application-default print-access-token 2>/dev/null)" \
    || die "no access token; run: gcloud auth application-default login"
  say "Sending one tiny request to $model in $project ($location). It contains no personal data."
  hdr="$(mktemp)"; chmod 600 "$hdr" # the token goes in a private file, never on the command line
  printf 'Authorization: Bearer %s\nx-goog-user-project: %s\nContent-Type: application/json\n' "$token" "$project" > "$hdr"
  reply="$(curl -sS --max-time 60 -w '\n%{http_code}' -H @"$hdr" \
    "https://$host/v1/projects/$project/locations/$location/publishers/google/models/$model:generateContent" \
    -d '{"contents":[{"role":"user","parts":[{"text":"Reply with the single word: ok"}]}]}')" || { rm -f "$hdr"; die "the request could not be sent"; }
  rm -f "$hdr"
  code="$(printf '%s' "$reply" | tail -n1)"; body="$(printf '%s' "$reply" | sed '$d')"
  if [ "$code" = 200 ]; then
    say "OK (HTTP 200). Vertex AI is reachable with your credentials."
    return 0
  fi
  printf 'HTTP %s\n%s\n' "$code" "$(printf '%s' "$body" | head -c 800)" >&2
  case "$body" in
    *"eligible paid billing account"*)
      say "" >&2
      say "Vertex AI refuses free-trial billing accounts. Upgrade the billing account to a paid" >&2
      say "account at https://console.cloud.google.com/billing (credits don't cover Vertex AI)." >&2 ;;
    *IAM_PERMISSION_DENIED*|*USER_PROJECT_DENIED*)
      say "" >&2
      say "If the project was created or changed in the last few minutes this is normal:" >&2
      say "permissions take 1-3 minutes to propagate. Wait a bit and run it again." >&2 ;;
  esac
  exit 1
}

# ---- teardown --------------------------------------------------------------------

cmd_teardown() {
  need_gcloud
  local project; project="$(target_project)"

  if ! project_exists "$project"; then
    say "Project $project does not exist; nothing to delete."
    if [ "$DRY_RUN" != 1 ]; then rm -f "$STATE_FILE"; fi
    return 0
  fi

  local state label default
  state="$(project_field "$project" lifecycleState)"
  label="$(project_field "$project" "labels.$LABEL_KEY")"
  default="$(gcloud config get-value project 2>/dev/null || true)"
  if [ "$state" = DELETE_REQUESTED ]; then
    say "Project $project is already scheduled for deletion (restore with: gcloud projects undelete $project)."
    if [ "$DRY_RUN" != 1 ]; then rm -f "$STATE_FILE"; fi
    return 0
  fi
  [ "$label" = "$LABEL_VALUE" ] || die "refusing: $project has no $LABEL_KEY=$LABEL_VALUE label, so this tool did not create it"
  [ "$project" != "$default" ] || die "refusing: $project is your default gcloud project"

  say "Will unlink billing from, and then delete, project: $project"
  say "Everything inside it goes with it. It stays recoverable for 30 days:"
  say "    gcloud projects undelete $project"
  confirm "Delete $project?" "$project"

  if billing_enabled "$project"; then run gcloud billing projects unlink "$project"; fi
  run gcloud projects delete "$project" --quiet
  if [ "$DRY_RUN" != 1 ]; then rm -f "$STATE_FILE"; fi
  unset_env_var_if GOOGLE_CLOUD_PROJECT "$project"

  say ""
  if [ "$DRY_RUN" = 1 ]; then
    say "Dry run: nothing was changed."
  else
    say "Done. Billing is unlinked and the project is scheduled for deletion."
    say "Your own gcloud login is untouched. To also forget it: gcloud auth application-default revoke"
  fi
}

case "${1:-help}" in
  setup)    cmd_setup ;;
  status)   cmd_status ;;
  probe)    cmd_probe ;;
  teardown) cmd_teardown ;;
  *)        sed -n '2,27p' "$0" | sed 's/^# \{0,1\}//' ;;
esac
