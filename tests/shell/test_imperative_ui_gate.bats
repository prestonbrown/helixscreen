#!/usr/bin/env bats
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Meta-tests for scripts/check_imperative_ui.py. A widget's lookup and its mutation
# usually sit in different functions, so the gate has to judge them per file: a
# per-function view reports a panel that caches every pointer in setup() as clean.

load helpers

setup() {
  cd "$BATS_TEST_DIRNAME/../.." || return 1
  DIR="$BATS_TEST_TMPDIR"
  SRC="$DIR/panel.cpp"
}

@test "every way of driving a looked-up widget is counted" {
  cat > "$DIR/setup.cpp" <<'CPP'
void Panel::setup(lv_obj_t* root) {
    title_ = lv_obj_find_by_name(root, "title");
    icon_ = helix::ui::find_required(root, "icon");
}

void Panel::update_title() {
    lv_label_set_text(title_, "x");
    lv_obj_set_hidden(icon_, true);
    lv_obj_set_style_bg_opa(icon_, 0, 0);
    lv_obj_add_event_cb(icon_, on_tap, LV_EVENT_CLICKED, this);
}
CPP
  cat > "$DIR/above.cpp" <<'CPP'
void Panel::update_title() {
    lv_label_set_text(title_, "x");
}

void Panel::setup(lv_obj_t* root) {
    title_ = lv_obj_find_by_name(root, "title");
}
CPP
  cat > "$DIR/widget.cpp" <<'CPP'
void Modal::on_show() {
    note_ = find_widget("note");
}

void Modal::update() {
    lv_label_set_text(note_, "x");
}
CPP
  cat > "$DIR/member.cpp" <<'CPP'
void bind(Row* row, lv_obj_t* root) {
    row->label = lv_obj_find_by_name(root, "label");
}

void refresh(Row* row) {
    lv_label_set_text(row->label, "x");
}
CPP
  cat > "$DIR/local.cpp" <<'CPP'
void Panel::setup(lv_obj_t* root) {
    lv_obj_t* title = lv_obj_find_by_name(root, "title");
    lv_label_set_text(title, "x");
}
CPP
  run python3 scripts/check_imperative_ui.py --list "$DIR"/*.cpp
  local row got
  for row in setup:4 above:1 widget:1 member:1 local:1; do
    got=$(grep -c "$DIR/${row%:*}.cpp:" <<<"$output")
    [ "$got" -eq "${row#*:}" ] || { echo "row: $row, counted $got"; echo "$output"; return 1; }
  done
}

@test "shared names, C++-created widgets, opt-outs, structural events and custom widgets are quiet" {
  cat > "$DIR/param.cpp" <<'CPP'
void Panel::setup(lv_obj_t* root) {
    lv_obj_t* label = lv_obj_find_by_name(root, "label");
    use(label);
}

static void paint(lv_obj_t* label) {
    lv_label_set_text(label, "x");
}
CPP
  cat > "$DIR/local.cpp" <<'CPP'
void Panel::setup(lv_obj_t* root) {
    lv_obj_t* btn = lv_obj_find_by_name(root, "btn");
    use(btn);
}

void Panel::add_row(lv_obj_t* list) {
    auto* btn = make_row(list);
    lv_obj_set_hidden(btn, true);
}
CPP
  cat > "$DIR/created.cpp" <<'CPP'
void Panel::setup(lv_obj_t* root) {
    badge_ = lv_obj_find_by_name(root, "badge");
}

void Panel::rebuild(lv_obj_t* root) {
    badge_ = lv_label_create(root);
    lv_label_set_text(badge_, "x");
}
CPP
  cat > "$DIR/optout.cpp" <<'CPP'
void Panel::setup(lv_obj_t* root) {
    title_ = lv_obj_find_by_name(root, "title");
}

void Panel::update() {
    lv_label_set_text(title_, "x");  // DECLARATIVE_OK: measured text
    lv_obj_add_event_cb(title_, on_gone, LV_EVENT_DELETE, this);
}
CPP
  cat > "$DIR/custom.cpp" <<'CPP'
void init() { lv_xml_register_widget("w", create, apply); }

void Panel::setup(lv_obj_t* root) {
    title_ = lv_obj_find_by_name(root, "title");
}

void Panel::update() {
    lv_label_set_text(title_, "x");
}
CPP
  run python3 scripts/check_imperative_ui.py --list "$DIR"/*.cpp
  [ "$status" -eq 0 ] || fail "$output"
  lacks ".cpp:" "$output"
}

@test "the gate fails above its baseline, passes at it, and fails under it only at a push" {
  cat > "$SRC" <<'CPP'
void Panel::setup(lv_obj_t* root) {
    title_ = lv_obj_find_by_name(root, "title");
}

void Panel::update() {
    lv_label_set_text(title_, "x");
}
CPP
  run python3 scripts/check_imperative_ui.py --max-allowed 0 "$SRC"
  [ "$status" -eq 1 ] || fail "$output"
  run python3 scripts/check_imperative_ui.py --max-allowed 1 "$SRC"
  [ "$status" -eq 0 ] || fail "$output"

  run python3 scripts/check_imperative_ui.py --max-allowed 3 "$SRC"
  [ "$status" -eq 0 ] || fail "under the baseline failed: $output"
  contains "ratchet the baseline down" "$output"
}
