// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_modal.h"

#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "helix_shared_callback.h"

#include <spdlog/spdlog.h>

#include <functional>
#include <string>
#include <utility>

/**
 * @file ui_runout_guidance_modal.h
 * @brief Runout guidance modal with 6 action buttons
 *
 * Shown when filament runout is detected during a print pause.
 * Provides buttons for: Load Filament, Unload Filament, Purge,
 * Resume Print, Cancel Print, and OK (dismiss when idle).
 *
 * Button-to-callback mapping:
 * - btn_load_filament   -> on_ok()        (primary action)
 * - btn_unload_filament -> on_quaternary() (unload before loading new)
 * - btn_purge           -> on_quinary()   (purge after loading)
 * - btn_resume          -> on_cancel()    (resume paused print)
 * - btn_cancel_print    -> on_tertiary()  (cancel print)
 * - btn_ok, btn_leave   -> on_senary()    (dismiss when idle, leave while paused)
 *
 * @example
 *   runout_modal_.set_on_load_filament([this]() { start_load(); });
 *   runout_modal_.set_on_resume([this]() { resume_print(); });
 *   runout_modal_.show(lv_screen_active());
 */

/**
 * @brief Runout guidance modal with 6 action buttons
 *
 * Derives from Modal base class for RAII lifecycle management.
 */
class RunoutGuidanceModal : public Modal {
  public:
    using Callback = helix::SharedCallback<void()>;

    RunoutGuidanceModal() {
        init_subjects();
    }

    /**
     * @brief Get human-readable name for logging
     * @return "Runout Guidance"
     */
    const char* get_name() const override {
        return "Runout Guidance";
    }

    /**
     * @brief Set whether the active backend recovers filament on resume.
     *
     * Drives the capability-aware layout: when true (e.g. Snapmaker U1, where
     * Resume runs AUTO_FEEDING), the message is set_refill_guidance()'s, the
     * manual Load/Unload/Purge row is hidden, and Resume is ringed and reads
     * "Load & Resume". When false (basic runout sensor), Load
     * stays prominent and the message reads "Load filament, then Resume."
     *
     * Safe to call only on the main thread (the modal is shown from the main
     * thread). Updates the C++-owned, component-scoped subject the XML binds to.
     *
     * @param autofeed_capable true if Resume alone recovers a runout
     */
    void set_autofeed_capable(bool autofeed_capable) {
        lv_subject_set_int(&autofeed_capable_subject_, autofeed_capable ? 1 : 0);
        publish_resume_text();
    }

    /**
     * @brief What an autofeed runout asks of the user: refill the feeder, or
     *        load what the refilled feeder now holds.
     *
     * @param message  The guidance, translated, naming the head and its feeder.
     * @param refilled true once the feeder that ran empty holds filament again.
     *                 False with Resume enabled reads as a stuck motion sensor.
     *
     * Main thread only.
     */
    void set_refill_guidance(const std::string& message, bool refilled) {
        if (message != lv_subject_get_string(&refill_message_subject_)) {
            lv_subject_set_string(&refill_message_subject_, message.c_str());
        }
        set_int_if_changed(&refilled_subject_, refilled ? 1 : 0);
    }

    /**
     * @brief Say how the user loads a runout head that Resume cannot load: @p message
     *        replaces the generic question over the Load/Unload/Purge row. Empty ends it.
     *
     * set_autofeed_capable(false) goes with it.
     * Main thread only.
     */
    void set_manual_reload_guidance(const std::string& message) {
        set_refill_guidance(message, /*refilled=*/false);
        set_int_if_changed(&manual_reload_subject_, message.empty() ? 0 : 1);
    }

    /**
     * @brief Say whether this showing is advisory or a real runout.
     *
     * Drives the global `runout_is_advisory` subject on_show() reads for the
     * header icon: 0 keeps the `alert` warning icon, 1 shows the neutral
     * `filament` icon. Call it before show().
     * A deliberate tap on the home Filament tile is advisory; a runout that
     * paused a print is not.
     *
     * EVERY show site must state its own value rather than inheriting the
     * previous one's. The subject is static and global (it survives
     * show/hide and outlives any one modal instance), so a surface that only
     * sets it in the advisory direction latches the neutral icon on for the rest
     * of the session and silently downgrades the warning affordance on the next
     * real runout dialog.
     *
     * Main thread only.
     *
     * @param advisory true for a user-initiated informational show, false for a
     *                 real runout
     */
    void set_advisory(bool advisory) {
        lv_subject_set_int(&advisory_subject_, advisory ? 1 : 0);
    }

    /**
     * @brief Gate the Resume button on first-gate (port) filament presence (#991).
     *
     * Drives the global `runout_resume_blocked` subject the XML binds
     * to btn_resume's disabled state. When true, Resume is greyed/disabled —
     * used on auto-feed backends while no filament is present at the active
     * tool's port. When false, Resume is enabled (the default for non-auto-feed
     * or unknown backends, which must never be gated).
     *
     * Safe to call only on the main thread. The FilamentRunoutHandler maintains
     * this from an observer on AmsState's active-tool port-present subject.
     *
     * @param blocked true to disable Resume, false to enable it
     */
    void set_resume_blocked(bool blocked) {
        port_blocks_resume_ = blocked;
        publish_resume_blocked();
    }

    /**
     * @brief Show what the printer is doing instead of the runout guidance,
     *        with every action disabled; an empty @p message ends it.
     *
     * For a pause the printer is busy in (switching to another toolhead,
     * heating, purging): nothing may be pressed until it finishes or fails,
     * except Cancel Print when @p cancel_allowed. Resume stays disabled
     * whatever set_resume_blocked() says, and comes back as that last said
     * once the message is empty. Unchanged values notify nothing. Main thread
     * only.
     */
    void set_switch_progress(const std::string& message, bool cancel_allowed = false) {
        const bool in_progress = !message.empty();
        if (in_progress && message != lv_subject_get_string(&switch_message_subject_)) {
            lv_subject_set_string(&switch_message_subject_, message.c_str());
        }
        switch_in_progress_ = in_progress;
        set_int_if_changed(&switch_in_progress_subject_, in_progress ? 1 : 0);
        set_int_if_changed(&cancel_blocked_subject_, in_progress && !cancel_allowed ? 1 : 0);
        publish_resume_blocked();
    }

    [[nodiscard]] static bool switch_in_progress() {
        return switch_in_progress_;
    }

    /// set_switch_progress()'s message for a switch to @p target_name, in the
    /// current language. Main thread only.
    [[nodiscard]] static std::string switching_text(const std::string& target_name);

    /**
     * @brief Offer "Use Another Toolhead" (#2137): continue the paused print on
     *        another loaded head.
     *
     * Set at every show from RunoutOtherHeadOverlay::available(); the button also
     * hides outside a pause. Main thread only.
     */
    void set_other_head_offered(bool offered) {
        lv_subject_set_int(&other_head_offered_subject_, offered ? 1 : 0);
    }

    /// @name Stepping aside for a panel
    ///
    /// The dialog closes, so it takes no touch and no key, without running
    /// set_on_hidden() or set_on_left(): what drives it carries on, and step_back()
    /// shows it again. drop_step_aside() gives the return up. Main thread only.
    /// @{
    void step_aside() {
        stepped_aside_ = true;
        hide();
    }
    void step_back(lv_obj_t* parent) {
        if (std::exchange(stepped_aside_, false)) {
            show(parent);
        }
    }
    void drop_step_aside() {
        stepped_aside_ = false;
    }
    [[nodiscard]] bool is_stepped_aside() const {
        return stepped_aside_;
    }
    /// @}

    /// Callback for the "Use Another Toolhead" button (btn_other_head). The
    /// dialog steps aside for the chooser: Back returns here.
    void set_on_use_other_head(Callback cb) {
        on_use_other_head_ = std::move(cb);
    }

    /// Subject the handler observes/binds; exposed so the handler can read the
    /// current gate state. Component-scoped, statically stored (survives
    /// show/hide). Never null after construction (init_subjects runs in ctor).
    static lv_subject_t* resume_blocked_subject() {
        return &resume_blocked_subject_;
    }

    /// The advisory subject set_advisory() drives. Same storage rules as
    /// resume_blocked_subject(): component-scoped, static, never null after
    /// construction. Exposed so a caller (or a test) can read the current form
    /// without going through an XML scope lookup.
    static lv_subject_t* advisory_subject() {
        return &advisory_subject_;
    }

    /// The subject set_other_head_offered() drives; same storage rules.
    static lv_subject_t* other_head_offered_subject() {
        return &other_head_offered_subject_;
    }

    /// The subjects set_switch_progress() drives; same storage rules.
    static lv_subject_t* switch_in_progress_subject() {
        return &switch_in_progress_subject_;
    }
    static lv_subject_t* switch_message_subject() {
        return &switch_message_subject_;
    }
    static lv_subject_t* cancel_blocked_subject() {
        return &cancel_blocked_subject_;
    }

    /**
     * @brief Get XML component name for lv_xml_create()
     * @return "runout_guidance_modal"
     */
    const char* component_name() const override {
        return "runout_guidance_modal";
    }

    /**
     * @brief Set callback for Load Filament button (btn_load_filament -> on_ok)
     * @param cb Callback function
     */
    void set_on_load_filament(Callback cb) {
        on_load_filament_ = std::move(cb);
    }

    /**
     * @brief Set callback for Unload Filament button (btn_unload_filament -> on_quaternary)
     * @param cb Callback function
     */
    void set_on_unload_filament(Callback cb) {
        on_unload_filament_ = std::move(cb);
    }

    /**
     * @brief Set callback for Purge button (btn_purge -> on_quinary)
     * @param cb Callback function
     */
    void set_on_purge(Callback cb) {
        on_purge_ = std::move(cb);
    }

    /**
     * @brief Set callback for Resume button (btn_resume -> on_cancel)
     * @param cb Callback function
     */
    void set_on_resume(Callback cb) {
        on_resume_ = std::move(cb);
    }

    /**
     * @brief Set callback for Cancel Print button (btn_cancel_print -> on_tertiary)
     * @param cb Callback function
     */
    void set_on_cancel_print(Callback cb) {
        on_cancel_print_ = std::move(cb);
    }

    /**
     * @brief Set callback for OK button when idle (btn_ok -> on_senary)
     * @param cb Callback function
     */
    void set_on_ok_dismiss(Callback cb) {
        on_ok_dismiss_ = std::move(cb);
    }

    /// Runs whenever the dialog closes, whatever closed it.
    void set_on_hidden(Callback cb) {
        on_hidden_ = std::move(cb);
    }

    /// Runs after set_on_hidden()'s callback when the user closed the dialog without
    /// answering it: its X or Close button, ESC, or a tap beside it. Installing it says
    /// a notice will stay to reopen the dialog, and the line under the buttons says so.
    void set_on_left(Callback cb) {
        on_left_ = std::move(cb);
    }

    /// @name Which handlers are currently installed
    ///
    /// Every on_*() below null-checks its callback and then hide()s (or stays
    /// open) regardless, so an unwired button is indistinguishable from a wired
    /// one at the UI: it closes the dialog and does nothing. That shipped once —
    /// the home tile's paused modal showed a live "Resume Print" that never
    /// resumed. These predicates let a test pin "this surface wired what its
    /// visible buttons promise" instead of asserting on a dialog that always
    /// looks correct.
    /// @{
    [[nodiscard]] bool has_load_filament_handler() const {
        return static_cast<bool>(on_load_filament_);
    }
    [[nodiscard]] bool has_unload_filament_handler() const {
        return static_cast<bool>(on_unload_filament_);
    }
    [[nodiscard]] bool has_purge_handler() const {
        return static_cast<bool>(on_purge_);
    }
    [[nodiscard]] bool has_resume_handler() const {
        return static_cast<bool>(on_resume_);
    }
    [[nodiscard]] bool has_cancel_print_handler() const {
        return static_cast<bool>(on_cancel_print_);
    }
    /// @}

  protected:
    // ESC closes without resuming or aborting: those take a button. While the
    // printer is busy inside the pause neither ESC nor the backdrop closes it:
    // what the printer is doing stays on screen until it ends.
    void on_escape() override {
        if (switch_in_progress_) {
            return;
        }
        hide(ModalCloseReason::EscKey);
    }
    void on_backdrop_tap() override {
        if (switch_in_progress_) {
            return;
        }
        hide(ModalCloseReason::BackdropTap);
    }
    /**
     * @brief Called after modal is created and visible
     *
     * Wires up all 6 buttons to their respective handlers.
     */
    void on_show() override;

    void on_hide() override {
        if (stepped_aside_) {
            return;
        }
        if (on_hidden_) {
            on_hidden_();
        }
        if (on_left_ && (close_reason_ == ModalCloseReason::ButtonPress ||
                         close_reason_ == ModalCloseReason::EscKey ||
                         close_reason_ == ModalCloseReason::BackdropTap)) {
            on_left_();
        }
    }

    /**
     * @brief Called when user clicks Load Filament button
     *
     * Invokes the load filament callback if set and keeps the modal open
     * (like Unload/Purge) so the user can purge after loading before resuming.
     */
    void on_ok() override {
        if (on_load_filament_) {
            on_load_filament_();
        }
        // Don't hide - user may want to purge after loading before resuming
    }

    /**
     * @brief Called when user clicks Resume button
     *
     * Invokes the resume callback if set, then hides the modal.
     */
    void on_cancel() override {
        if (on_resume_) {
            on_resume_();
        }
        hide();
    }

    /**
     * @brief Called when user clicks Cancel Print button
     *
     * Invokes the cancel print callback if set. Does NOT hide the modal - the
     * callback owns that, and only on the confirmed path.
     *
     * Cancel Print raises a confirmation (helix::ui::dispatch_cancel_print), so
     * this press no longer decides anything; it asks a question. Hiding here put
     * the dialog into its exit animation while the confirmation was still going
     * up, so declining left a bare screen - and on the runout path it did not
     * come back: check_and_show_runout_guidance() early-returns on
     * runout_modal_shown_for_pause_, which clears only on a transition to
     * Printing/Idle/Complete/Cancelled/Error. A user who reconsidered a cancel
     * mid-pause lost Load, Unload, Purge and Resume for the rest of that pause.
     *
     * Both callers pass dispatch_cancel_print() an `on_confirmed` that closes
     * this dialog, so an accepted cancel still tears it down. A caller that wires
     * on_cancel_print_ without closing anything leaves the dialog open on press;
     * that is only reachable where the XML shows btn_cancel_print at all, i.e.
     * print_state_enum == 2.
     */
    void on_tertiary() override {
        if (on_cancel_print_) {
            on_cancel_print_();
        }
    }

    /**
     * @brief Called when user clicks Unload Filament button
     *
     * Invokes the unload callback if set. Does not hide modal
     * since user may want to load after unload.
     */
    void on_quaternary() override {
        if (on_unload_filament_) {
            on_unload_filament_();
        }
        // Don't hide - user may want to load after unload
    }

    /**
     * @brief Called when user clicks Purge button
     *
     * Invokes the purge callback if set. Does not hide modal
     * since user may want to purge multiple times.
     */
    void on_quinary() override {
        if (on_purge_) {
            on_purge_();
        }
        // Don't hide - user may want to purge multiple times
    }

    /**
     * @brief Called when user clicks Close (idle) or the X (paused)
     *
     * Invokes the ok dismiss callback if set, then hides the modal. The only button
     * that closes with ButtonPress: Resume and Cancel Print answer the dialog.
     */
    void on_senary() override {
        if (on_ok_dismiss_) {
            on_ok_dismiss_();
        }
        hide(ModalCloseReason::ButtonPress);
    }

  private:
    bool stepped_aside_ = false;
    Callback on_load_filament_;
    Callback on_unload_filament_;
    Callback on_purge_;
    Callback on_resume_;
    Callback on_cancel_print_;
    Callback on_ok_dismiss_;
    Callback on_use_other_head_;
    Callback on_hidden_;
    Callback on_left_;

    static void other_head_button_cb(lv_event_t* e) {
        auto* self = static_cast<RunoutGuidanceModal*>(lv_event_get_user_data(e));
        if (self && self->on_use_other_head_) {
            self->on_use_other_head_();
        }
    }

    // Capability subject driving the capable-aware layout (0 = manual Load
    // prominent, 1 = autofeed: Resume-first, manual row demoted). C++-owned and
    // registered globally — NOT an XML <subjects> block. XML <subjects> are
    // heap-freed before modal callbacks fire; a statically-stored subject
    // survives across show/hide cycles and multiple instantiations. Global, not
    // component-scoped, so the nested modal_button_row can resolve it too.
    static inline helix::Subject autofeed_capable_subject_{};
    // Resume-gate subject (#991): 1 = block (disable Resume), 0 = allow.
    // Default 0 so non-auto-feed / unknown backends are never gated.
    // Global like autofeed_capable_subject_.
    static inline helix::Subject resume_blocked_subject_{};
    // Header-icon subject: 1 = advisory (neutral filament icon), 0 = real runout
    // (alert icon). Lives here, with the modal's other two subjects, rather than on any one
    // consumer — it describes THIS dialog, and an owner-specific home made it look like one
    // surface's private state when all three share it. Default 0: a caller that forgets
    // set_advisory() gets the warning icon, which is the safe direction to fail.
    static inline helix::Subject advisory_subject_{};
    // 1 = offer "Use Another Toolhead" (#2137). Default 0: never offered unless
    // the show site says the filament system can do it.
    static inline helix::Subject other_head_offered_subject_{};
    // 1 while set_switch_progress() holds a message: the guidance and every
    // button give way to it.
    static inline helix::Subject switch_in_progress_subject_{};
    static inline helix::Subject switch_message_subject_{};
    // 1 while Cancel Print is disabled too: a switch HelixScreen sent, which
    // ends on its own; the printer's own work leaves it enabled.
    static inline helix::Subject cancel_blocked_subject_{};
    static inline char switch_message_buf_[192] = {};
    // set_refill_guidance()'s message, and 1 once the feeder is refilled.
    static inline helix::Subject refill_message_subject_{};
    static inline helix::Subject refilled_subject_{};
    // 1 while set_manual_reload_guidance() holds a message.
    static inline helix::Subject manual_reload_subject_{};
    static inline char refill_message_buf_[256] = {};
    // 1 when this showing leaves a notice behind (set_on_left()).
    static inline helix::Subject leaves_notice_subject_{};
    // btn_resume's label: Resume also loads the head on an autofeed backend.
    static inline helix::Subject resume_text_subject_{};
    static inline char resume_text_buf_[64] = {};
    // What set_resume_blocked() last said, and whether a switch is shown;
    // runout_resume_blocked carries either.
    static inline bool port_blocks_resume_ = false;
    static inline bool switch_in_progress_ = false;
    static inline bool subjects_initialized_ = false;

    static void set_int_if_changed(lv_subject_t* subject, int value) {
        if (lv_subject_get_int(subject) != value) {
            lv_subject_set_int(subject, value);
        }
    }

    static void publish_resume_text();

    static void publish_resume_blocked() {
        set_int_if_changed(&resume_blocked_subject_,
                           port_blocks_resume_ || switch_in_progress_ ? 1 : 0);
    }

    static void init_subjects() {
        if (subjects_initialized_)
            return;
        subjects_initialized_ = true;

        autofeed_capable_subject_.init_int(0);
        resume_blocked_subject_.init_int(0);
        advisory_subject_.init_int(0);
        other_head_offered_subject_.init_int(0);
        switch_in_progress_subject_.init_int(0);
        cancel_blocked_subject_.init_int(0);
        switch_message_subject_.init_string(switch_message_buf_, "");
        refill_message_subject_.init_string(refill_message_buf_, "");
        refilled_subject_.init_int(0);
        manual_reload_subject_.init_int(0);
        leaves_notice_subject_.init_int(0);
        resume_text_subject_.init_string(resume_text_buf_, "");
        publish_resume_text();
        port_blocks_resume_ = false;
        switch_in_progress_ = false;

        lv_xml_register_subject(nullptr, "runout_autofeed_capable", &autofeed_capable_subject_);
        lv_xml_register_subject(nullptr, "runout_resume_blocked", &resume_blocked_subject_);
        lv_xml_register_subject(nullptr, "runout_is_advisory", &advisory_subject_);
        lv_xml_register_subject(nullptr, "runout_other_head_offered", &other_head_offered_subject_);
        lv_xml_register_subject(nullptr, "runout_switch_in_progress", &switch_in_progress_subject_);
        lv_xml_register_subject(nullptr, "runout_switch_message", &switch_message_subject_);
        lv_xml_register_subject(nullptr, "runout_cancel_blocked", &cancel_blocked_subject_);
        lv_xml_register_subject(nullptr, "runout_refill_message", &refill_message_subject_);
        lv_xml_register_subject(nullptr, "runout_refilled", &refilled_subject_);
        lv_xml_register_subject(nullptr, "runout_manual_reload", &manual_reload_subject_);
        lv_xml_register_subject(nullptr, "runout_resume_text", &resume_text_subject_);
        lv_xml_register_subject(nullptr, "runout_leaves_notice", &leaves_notice_subject_);

        StaticSubjectRegistry::instance().register_deinit("RunoutGuidanceModal", []() {
            if (!subjects_initialized_)
                return;
            lv_xml_unregister_subject(nullptr, "runout_autofeed_capable");
            lv_xml_unregister_subject(nullptr, "runout_resume_blocked");
            lv_xml_unregister_subject(nullptr, "runout_is_advisory");
            lv_xml_unregister_subject(nullptr, "runout_other_head_offered");
            lv_xml_unregister_subject(nullptr, "runout_switch_in_progress");
            lv_xml_unregister_subject(nullptr, "runout_switch_message");
            lv_xml_unregister_subject(nullptr, "runout_cancel_blocked");
            lv_xml_unregister_subject(nullptr, "runout_refill_message");
            lv_xml_unregister_subject(nullptr, "runout_refilled");
            lv_xml_unregister_subject(nullptr, "runout_manual_reload");
            lv_xml_unregister_subject(nullptr, "runout_resume_text");
            lv_xml_unregister_subject(nullptr, "runout_leaves_notice");
            autofeed_capable_subject_.reset();
            resume_blocked_subject_.reset();
            advisory_subject_.reset();
            other_head_offered_subject_.reset();
            switch_in_progress_subject_.reset();
            switch_message_subject_.reset();
            cancel_blocked_subject_.reset();
            refill_message_subject_.reset();
            refilled_subject_.reset();
            manual_reload_subject_.reset();
            leaves_notice_subject_.reset();
            resume_text_subject_.reset();
            subjects_initialized_ = false;
        });
    }
};
