// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "macro_param_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_error_reporting.h"
#include "ui_event_safety.h"
#include "ui_modal.h"
#include "ui_nav.h"

#include "core/static_panel_registry.h"
#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "core/text_io.h"
#include "device_display_name.h"
#include "form_panel_overlay.h"
#include "lvgl.h"
#include "subject_managed_panel.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <iterator>
#include <vector>

using namespace helix;

std::string helix::macro_param_placeholder(const MacroParam& param) {
    if (param.default_kind == MacroDefaultKind::Expression) {
        // The value exists only on the printer, and the template source that
        // computes it is not something the user could type back in.
        return lv_tr("Printer default");
    }
    return param.default_value.empty() ? param.name : param.default_value;
}

MacroParamOverlay& helix::get_macro_param_overlay() {
    return lazy_global<MacroParamOverlay>("MacroParamOverlay");
}

namespace {

/// Save mode (1) re-titles the panel, swaps Run for Save and reveals the
/// "Ask for parameters" toggle; run mode (0) hides all of that.
helix::Subject s_save_mode_subject{};
/// The "Ask for parameters" toggle: 1 = prompt with these values prefilled,
/// 0 = run with them without asking.
helix::Subject s_ask_subject{};
/// The title: "Run <macro>" or "Default Parameters".
char s_title_buf[128] = "";
helix::Subject s_title_subject{};
/// The macro's name, shown at the top of the fields in save mode.
char s_subtitle_buf[128] = "";
helix::Subject s_subtitle_subject{};
bool s_subjects_registered = false;
SubjectManager s_subjects;

/// XML subjects for the panel. Idempotent; deinit is self-registered with
/// StaticSubjectRegistry so a rebuilt component scope never outlives them.
void register_panel_subjects() {
    if (s_subjects_registered)
        return;
    s_save_mode_subject.init_int(0);
    s_ask_subject.init_int(1);
    s_title_subject.init_string(s_title_buf, nullptr, sizeof(s_title_buf), "");
    s_subtitle_subject.init_string(s_subtitle_buf, nullptr, sizeof(s_subtitle_buf), "");
    s_subjects.publish("macro_param_save_mode", &s_save_mode_subject);
    s_subjects.publish("macro_param_ask", &s_ask_subject);
    s_subjects.publish("macro_param_title", &s_title_subject);
    s_subjects.publish("macro_param_subtitle", &s_subtitle_subject);
    StaticSubjectRegistry::instance().register_deinit("MacroParamOverlaySubjects", []() {
        s_subjects.deinit_all();
        s_subjects_registered = false;
    });
    s_subjects_registered = true;
}

void publish_run_title(const std::string& macro_name) {
    lv_subject_set_string(
        &s_title_subject,
        fmt::format(fmt::runtime(lv_tr("Run {}")), get_display_name(macro_name, DeviceType::MACRO))
            .c_str());
}

} // namespace

namespace helix {
class MacroParamOverlay::Dialog : public Modal {
  public:
    explicit Dialog(MacroParamOverlay& owner) : owner_(owner) {}

    HELIX_KIND_TAG(MacroParamOverlay::Dialog)

    const char* get_name() const override {
        return "Macro Parameters Dialog";
    }
    const char* component_name() const override {
        return "macro_param_modal";
    }

  protected:
    void on_show() override {
        wire_ok_button("btn_run");
        wire_cancel_button("btn_secondary");
        owner_.populate_param_fields();
        helix::ui::wire_form_fields(dialog(), find_widget("dialog_footer"));
    }
    void on_hide() override {
        owner_.on_dismissed();
    }
    void on_ok() override {
        owner_.on_run_clicked();
    }

  private:
    MacroParamOverlay& owner_;
};
} // namespace helix

MacroParamOverlay::MacroParamOverlay() = default;
MacroParamOverlay::~MacroParamOverlay() = default;

bool MacroParamOverlay::fits_dialog(size_t fields, UiBreakpoint tier) {
    return fields >= 1 && fields <= kMaxDialogFields && tier >= UiBreakpoint::Small;
}

lv_obj_t* MacroParamOverlay::surface() const {
    return dialog_ && dialog_->is_visible() ? dialog_->dialog() : get_root();
}

void MacroParamOverlay::dismiss() {
    if (dialog_ && dialog_->is_visible()) {
        dialog_->hide();
    } else {
        close();
    }
}

bool MacroParamOverlay::show_for_macro(lv_obj_t* parent, const std::string& macro_name,
                                       const std::vector<MacroParam>& params,
                                       MacroExecuteCallback on_execute,
                                       const std::map<std::string, std::string>& prefill) {
    if (surface()) {
        return refuse_second_open(macro_name);
    }
    macro_name_ = macro_name;
    params_ = params;
    prefill_ = prefill;
    on_execute_ = std::move(on_execute);
    raw_mode_ = false;
    save_mode_ = false;
    register_panel_subjects();
    lv_subject_set_int(&s_save_mode_subject, 0);
    publish_run_title(macro_name_);
    return open(parent);
}

bool MacroParamOverlay::show_for_unknown_params(lv_obj_t* parent, const std::string& macro_name,
                                                MacroExecuteCallback on_execute,
                                                const std::map<std::string, std::string>& prefill) {
    if (surface()) {
        return refuse_second_open(macro_name);
    }
    macro_name_ = macro_name;
    params_.clear();
    prefill_ = prefill;
    on_execute_ = std::move(on_execute);
    raw_mode_ = true;
    save_mode_ = false;
    register_panel_subjects();
    lv_subject_set_int(&s_save_mode_subject, 0);
    publish_run_title(macro_name_);
    return open(parent);
}

bool MacroParamOverlay::show_for_defaults(lv_obj_t* parent, const std::string& macro_name,
                                          const std::vector<MacroParam>& params,
                                          const MacroParamDefaultRecord& record,
                                          MacroParamSaveCallback on_save) {
    if (surface()) {
        return refuse_second_open(macro_name);
    }
    macro_name_ = macro_name;
    params_ = params;
    prefill_ = record.values;
    on_execute_ = nullptr;
    on_save_ = std::move(on_save);
    raw_mode_ = params.empty();
    save_mode_ = true;
    register_panel_subjects();
    lv_subject_set_int(&s_save_mode_subject, 1);
    lv_subject_set_int(&s_ask_subject, record.ask_for_params ? 1 : 0);
    lv_subject_set_string(&s_title_subject, lv_tr("Default Parameters"));
    return open(parent);
}

bool MacroParamOverlay::refuse_second_open(const std::string& macro_name) {
    spdlog::warn("[MacroParamOverlay] Already open: '{}' not shown", macro_name);
    return false;
}

bool MacroParamOverlay::open(lv_obj_t* parent) {
    lv_subject_set_string(&s_subtitle_subject, macro_name_.c_str());
    textareas_.clear();
    raw_textarea_ = nullptr;

    lv_subject_t* tier = theme_manager_get_breakpoint_subject();
    const bool as_dialog = !save_mode_ && fits_dialog(raw_mode_ ? 1 : params_.size(),
                                                      tier ? as_breakpoint(lv_subject_get_int(tier))
                                                           : UiBreakpoint::Medium);
    if (as_dialog && !dialog_) {
        dialog_ = std::make_unique<Dialog>(*this);
    }
    if (!(as_dialog ? dialog_->show(parent) : show(parent))) {
        spdlog::error("[MacroParamOverlay] Failed to show the {}{}", as_dialog ? "dialog" : "page",
                      raw_mode_ ? " (raw mode)" : "");
        raw_mode_ = false;
        on_execute_ = nullptr;
        on_save_ = nullptr;
        return false;
    }
    return true;
}

void MacroParamOverlay::register_callbacks() {
    register_xml_callbacks({
        {"macro_param_run_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<MacroParamOverlay>(e))
                 self->on_run_clicked();
         }},
        {"macro_param_save_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<MacroParamOverlay>(e))
                 self->on_save_clicked();
         }},
        {"macro_param_ask_cb",
         [](lv_event_t* e) {
             lv_obj_t* toggle = static_cast<lv_obj_t*>(lv_event_get_target(e));
             if (toggle)
                 lv_subject_set_int(&s_ask_subject,
                                    lv_obj_has_state(toggle, LV_STATE_CHECKED) ? 1 : 0);
         }},
    });
}

void MacroParamOverlay::before_show() {
    populate_param_fields();
    helix::ui::wire_form_fields(lv_obj_find_by_name(get_root(), "overlay_content"));
}

void MacroParamOverlay::on_run_clicked() {
    if (!on_execute_ || save_mode_) {
        return; // answered already, or the tap is not for this mode
    }
    if (refuse_unparsed_raw_text()) {
        return;
    }
    if (refuse_missing_number()) {
        return;
    }
    // Moved out first so a second tap cannot answer twice.
    MacroExecuteCallback execute = std::move(on_execute_);
    on_execute_ = nullptr;
    const MacroParamResult values = collect_values();
    close_then("MacroParamOverlay::run", [execute, values]() { execute(values); });
}

void MacroParamOverlay::close_then(const char* tag, std::function<void()> answer) {
    if (dialog_ && dialog_->is_visible()) {
        dialog_->hide(ModalCloseReason::ButtonPress);
        answer();
        return;
    }
    // The pop is queued ahead of whatever the answer opens.
    helix::nav::go_back_then(tag, std::move(answer));
}

void MacroParamOverlay::on_save_clicked() {
    if (!on_save_ || !save_mode_) {
        return;
    }
    if (refuse_unparsed_raw_text()) {
        return;
    }
    // Every field the user filled becomes a saved value, whatever side of
    // the params/variables split it would run on; the run path re-splits
    // by the declared shapes when it sends them.
    const MacroParamResult collected = collect_values();
    MacroParamDefaultRecord record;
    record.values = collected.params;
    record.values.insert(collected.variables.begin(), collected.variables.end());
    // A bare KEY= in the free-form text leaves the macro its own default,
    // which is what an absent value already means.
    for (auto it = record.values.begin(); it != record.values.end();) {
        it = it->second.empty() ? record.values.erase(it) : std::next(it);
    }
    record.ask_for_params = lv_subject_get_int(&s_ask_subject) != 0;
    MacroParamSaveCallback save = std::move(on_save_);
    on_save_ = nullptr;
    close_then("MacroParamOverlay::save", [save, record]() { save(record); });
}

void MacroParamOverlay::on_dismissed() {
    on_execute_ = nullptr;
    on_save_ = nullptr;
    on_ui_destroyed();
}

void MacroParamOverlay::on_ui_destroyed() {
    // raw_mode_ belongs to the open request, not the tree: show() can drop a stale tree
    // after the request set it.
    raw_textarea_ = nullptr;
    textareas_.clear();
}

void MacroParamOverlay::populate_param_fields() {
    lv_obj_t* param_list = lv_obj_find_by_name(surface(), "param_list");
    if (!param_list) {
        spdlog::error("[MacroParamOverlay] param_list container not found");
        return;
    }

    textareas_.clear();

    if (raw_mode_) {
        const char* attrs[] = {"label",       lv_tr("Parameters"),
                               "placeholder", lv_tr("e.g. NAME=my_var VALUE=123"),
                               nullptr,       nullptr};
        lv_obj_t* field = static_cast<lv_obj_t*>(lv_xml_create(param_list, "form_field", attrs));
        if (field) {
            raw_textarea_ = lv_obj_find_by_name(field, "field_input");
        }
        if (raw_textarea_ && !prefill_.empty()) {
            lv_textarea_set_text(raw_textarea_, format_raw_macro_params(prefill_).c_str());
        }
        spdlog::debug("[MacroParamOverlay] Created raw param field for {}", macro_name_);
        return;
    }

    for (const auto& param : params_) {
        std::string display_name = param.name;
        display_name = helix::text_io::to_lower(display_name);
        if (!display_name.empty()) {
            std::replace(display_name.begin(), display_name.end(), '_', ' ');
            display_name[0] = static_cast<char>(::toupper(display_name[0]));
        }

        // The hint an empty field shows; an empty field leaves the macro its own default.
        const std::string placeholder = macro_param_placeholder(param);

        // Create form_field component (label + themed text_input with keyboard wiring)
        const char* attrs[] = {
            "label", display_name.c_str(), "placeholder", placeholder.c_str(), nullptr, nullptr};
        lv_obj_t* field = static_cast<lv_obj_t*>(lv_xml_create(param_list, "form_field", attrs));
        if (!field) {
            spdlog::warn("[MacroParamOverlay] Failed to create form_field for {}", param.name);
            // An empty slot keeps every later field at its parameter's index;
            // collect_values() skips it.
            textareas_.push_back(nullptr);
            continue;
        }

        lv_obj_t* textarea = lv_obj_find_by_name(field, "field_input");
        // A prefill is the field's text, so Run sends it unless the user clears it.
        if (auto it = prefill_.find(param.name); textarea && it != prefill_.end()) {
            lv_textarea_set_text(textarea, it->second.c_str());
        }

        textareas_.push_back(textarea);
    }

    spdlog::debug("[MacroParamOverlay] Created {} param fields for {}", params_.size(),
                  macro_name_);
}

bool MacroParamOverlay::refuse_missing_number() const {
    for (size_t i = 0; i < params_.size(); ++i) {
        if (!params_[i].number_required) {
            continue;
        }
        const char* text =
            i < textareas_.size() && textareas_[i] ? lv_textarea_get_text(textareas_[i]) : "";
        const std::string value = text ? text : "";
        if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos) {
            NOTIFY_WARNING("{}: {}", lv_tr("Invalid parameter"), params_[i].name);
            return true;
        }
    }
    return false;
}

MacroParamResult MacroParamOverlay::collect_values() const {
    MacroParamResult result;

    if (raw_mode_ && raw_textarea_) {
        const char* text = lv_textarea_get_text(raw_textarea_);
        if (text && text[0] != '\0') {
            result.params = parse_raw_macro_params(text);
        }
        return result;
    }

    for (size_t i = 0; i < params_.size() && i < textareas_.size(); ++i) {
        if (!textareas_[i]) {
            continue;
        }
        const char* text = lv_textarea_get_text(textareas_[i]);
        if (text && text[0] != '\0') {
            if (params_[i].is_variable) {
                result.variables[params_[i].name] = text;
            } else {
                result.params[params_[i].name] = text;
            }
        }
    }

    return result;
}

bool MacroParamOverlay::refuse_unparsed_raw_text() const {
    if (!raw_mode_ || !raw_textarea_) {
        return false;
    }
    const char* text = lv_textarea_get_text(raw_textarea_);
    std::vector<std::string> rejected;
    (void)parse_raw_macro_params(text ? text : "", &rejected);
    if (rejected.empty()) {
        return false;
    }
    NOTIFY_WARNING("{}: {}", lv_tr("Invalid parameter"), rejected.front());
    return true;
}
