#include "settings_manager.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>

#include <cstdint>

extern "C" {
#include <aether_radio/x6100_control/control.h>
}

int32_t SettingsManager::spectrum_color_validate(int32_t full) {
    uint8_t r = (full >> 16) & 0xFF;
    uint8_t g = (full >> 8)  & 0xFF;
    uint8_t b =  full        & 0xFF;
    // r = r < 160 ? 160 : r;
    // g = g < 160 ? 160 : g;
    // b = b < 160 ? 160 : b;
    return 0xFF000000 | (r << 16) | (g << 8) | b;
}

// SettingsManager implementation.
//
// Band/mode switching semantics (aligned with old src/cfg/band.c):
//   - Explicit band switch: setting p_band_id triggers an observer that calls
//     switch_band(implicit=false). Save the pending writes of the current band,
//     then load all band params of the new band EXCEPT current_vfo (the active
//     VFO reference stays the same VFO).
//   - Implicit switch: when a VFO frequency is tuned into a different band
//     (via cp_fg_freq or the active p_band_vfo*_freq), an observer triggers a
//     band switch. The active VFO's frequency that caused the switch is kept,
//     but its mode/att/pre/agc are loaded from the new band.
//   - Switch mode: the user changed the mode. Save pending mode writes and
//     load the mode params for the new mode.
//
// All loads use Parameter::load(), which reads the context_id bound via
// set_context_id() — no context threading through every call.

SettingsManager::SettingsManager()
    : // Computed front-panel frequency: the frequency of the active VFO of the
      // current band. The compute function reads the band VFO params; the
      // reverse function writes back into the active VFO's frequency param.
      // Sources (VFO frequency params + current_vfo) are bound once in
      // init_load() via ComputedParameter::bind().
      // The background VFO frequency is the complement of the active one.
      cp_fg_freq([this]() { return fg_freq_get(); }, [this](int32_t freq) { fg_freq_set(freq); }),
      cp_bg_freq([this]() { return bg_freq_get(); }, [this](int32_t freq) { bg_freq_set(freq); }),

      // Computed current mode: the mode of the active VFO of the current band.
      // Analogous to cp_fg_freq. Sources (VFO mode params + current_vfo) are
      // bound once in init_load(); an observer on this subject triggers
      // switch_mode() whenever the current mode changes.
      cp_cur_mode([this]() { return cur_mode_get(); }, [this](int32_t mode) { cur_mode_set(mode); }),

      // Computed current VFO's att/pre/agc. The compute fns read the active
      // VFO's value; the reverse fns write back into it.
      cp_cur_att([this]() { return cur_att_get(); }, [this](int32_t att) { cur_att_set(att); }),
      cp_cur_pre([this]() { return cur_pre_get(); }, [this](int32_t pre) { cur_pre_set(pre); }),
      cp_cur_agc([this]() { return cur_agc_get(); }, [this](int32_t agc) { cur_agc_set(agc); }),

      // Computed current filter params. The compute fns derive the effective
      // filter edges/bw from the MODE-scoped filter params (and key_tone for
      // CW) according to the active mode's category; the reverse fns write
      // back into filter_low/filter_high. Sources are bound in init_load().
      cp_cur_filter_low([this]() { return cur_filter_low_compute(); },
                        [this](int32_t v) { cur_filter_low_reverse(v); }),
      cp_cur_filter_high([this]() { return cur_filter_high_compute(); },
                         [this](int32_t v) { cur_filter_high_reverse(v); }),
      cp_cur_filter_bw([this]() { return cur_filter_bw_compute(); }, [this](int32_t v) { cur_filter_bw_reverse(v); }),
      cp_cur_filter_shift([this]() { return cur_filter_shift_compute(); },
                          [this](int32_t v) { cur_filter_shift_reverse(v); }),

      // Computed effective squelch: p_sql_fm for NFM/WFM, p_squelch otherwise.
      // Sources (p_squelch, p_sql_fm, cp_cur_mode) are bound in init_load().
      cp_cur_sql([this]() { return cur_sql_compute(); }, [this](int32_t v) { cur_sql_reverse(v); })

{
    // All Parameter members self-register via NSDMI in the header — no
    // registration calls needed here. The constructor is empty.
}

SettingsManager::~SettingsManager() {
    stop_flush_thread();
}

void SettingsManager::reset_state() {
    // Emits no notifications of its own: the caller (init_load) holds a single
    // NotifySuppressGuard over the reset+reload so observers never see a
    // half-reset state and are delivered once with the final loaded values.
    // Drop the internal observers first so the parameter resets below cannot
    // trigger a band/mode switch.
    switch_mode_obs_.reset();
    band_id_obs_.reset();
    vfoa_freq_obs_.reset();
    vfob_freq_obs_.reset();
    cw_filter_obs_.reset();
    key_tone_obs_.reset();

    // Unbind every computed parameter from its sources.
    cp_fg_freq.clear_sources();
    cp_bg_freq.clear_sources();
    cp_cur_mode.clear_sources();
    cp_cur_att.clear_sources();
    cp_cur_pre.clear_sources();
    cp_cur_agc.clear_sources();
    cp_cur_filter_low.clear_sources();
    cp_cur_filter_high.clear_sources();
    cp_cur_filter_bw.clear_sources();
    cp_cur_filter_shift.clear_sources();
    cp_cur_sql.clear_sources();

    // Restore every registered parameter to its construction-time default and
    // zero its context so no stale band/mode context survives.
    for (ParamBase *p : global_params_) {
        p->set_context_id(0);
        p->reset();
    }
    for (ParamBase *p : band_params_) {
        p->set_context_id(0);
        p->reset();
    }
    for (ParamBase *p : mode_params_) {
        p->set_context_id(0);
        p->reset();
    }

    // VFO params are deliberately not registered: reset them explicitly.
    ParamBase *vfo_params[] = {
        &p_band_vfoa_freq, &p_band_vfob_freq, &p_band_vfoa_mode, &p_band_vfob_mode, &p_band_vfoa_att,
        &p_band_vfob_att,  &p_band_vfoa_pre,  &p_band_vfob_pre,  &p_band_vfoa_agc,  &p_band_vfob_agc,
    };
    for (ParamBase *p : vfo_params) {
        p->set_context_id(0);
        p->reset();
    }

    // Transverter params are not registered either, but their context_id is the
    // fixed transverter number (0/1) and must be preserved across the reset.
    ParamBase *transverter_params[] = {
        &p_transverter_0_from, &p_transverter_0_to, &p_transverter_0_shift,
        &p_transverter_1_from, &p_transverter_1_to, &p_transverter_1_shift,
    };
    for (ParamBase *p : transverter_params) {
        p->reset();
    }

    pending_writes_.clear();
    band_id_            = 0;
    mode_group_id_      = 0;
    band_switch_active_ = false;
}

void SettingsManager::init_load(void (*on_db_error)(const char *msg)) {
    // One guard for the whole reset+reload: external observers see a single
    // coalesced round of notifications with the final loaded values, never the
    // defaults applied by reset_state(). The internal VFO/band/mode observers
    // are subscribed only after this scope, so the deferred initial values
    // cannot trigger a spurious band/mode switch.
    {
        NotifySuppressGuard guard;

        // Idempotent: bring the manager back to a clean state (observers dropped,
        // computed params unbound, values reset to defaults, contexts zeroed)
        // before reloading, so a repeated init_load does not accumulate observers
        // or leak the previous context/values.
        reset_state();

        // Global params (flat `params` table; context_id is ignored). The unified
        // ParamBase registry now includes p_pwr (float), p_encoder_bind (text) and
        // p_band_id (the persisted current band), so the non-int32 special cases
        // no longer need explicit load calls.
        for (ParamBase *p : global_params_) {
            int rc = p->load(0);
            if (rc != SUCCESS && rc != NOT_FOUND && on_db_error) {
                char msg[64];
                std::snprintf(msg, sizeof(msg), "Failed to load %s", p->db_name());
                on_db_error(msg);
            }
        }

        // The starting band comes from the persisted global parameter.
        band_id_ = p_band_id.get();

        set_band_context(band_id_);

        load_band_all(band_id_);

        // Transverter params are loaded individually (fixed context_id = the
        // transverter number). NOT_FOUND keeps the default value.
        p_transverter_0_from.load(0);
        p_transverter_0_to.load(0);
        p_transverter_0_shift.load(0);
        p_transverter_1_from.load(1);
        p_transverter_1_to.load(1);
        p_transverter_1_shift.load(1);

        // Bind the computed fg_freq to its sources (VFO frequency params +
        // current_vfo) so it recomputes automatically when they change.
        cp_fg_freq.bind(p_band_vfoa_freq);
        cp_fg_freq.bind(p_band_vfob_freq);
        cp_fg_freq.bind(p_band_current_vfo);

        // Recompute fg_freq from the freshly loaded band params.
        cp_fg_freq.recompute();

        // Bind the computed cur_mode to its sources (VFO mode params + current_vfo)
        // and recompute it BEFORE deriving the mode id, so the initial recompute
        // does not fire switch_mode().
        cp_cur_mode.bind(p_band_vfoa_mode);
        cp_cur_mode.bind(p_band_vfob_mode);
        cp_cur_mode.bind(p_band_current_vfo);
        cp_cur_mode.recompute();

        // The starting mode is the active VFO's mode of the restored band.
        mode_group_id_ = mode_group((x6100_mode_t)cp_cur_mode.get());

        set_mode_context(mode_group_id_);

        load_mode_all();

        // Bind the computed current VFO att/pre/agc and the background VFO
        // frequency to their sources and recompute from the freshly loaded params.
        cp_cur_att.bind(p_band_vfoa_att);
        cp_cur_att.bind(p_band_vfob_att);
        cp_cur_att.bind(p_band_current_vfo);
        cp_cur_att.recompute();

        cp_cur_pre.bind(p_band_vfoa_pre);
        cp_cur_pre.bind(p_band_vfob_pre);
        cp_cur_pre.bind(p_band_current_vfo);
        cp_cur_pre.recompute();

        cp_cur_agc.bind(p_band_vfoa_agc);
        cp_cur_agc.bind(p_band_vfob_agc);
        cp_cur_agc.bind(p_band_current_vfo);
        cp_cur_agc.recompute();

        cp_bg_freq.bind(p_band_vfoa_freq);
        cp_bg_freq.bind(p_band_vfob_freq);
        cp_bg_freq.bind(p_band_current_vfo);
        cp_bg_freq.recompute();

        // Bind the computed filter params to their sources (filter_low/high +
        // key_tone) so reverse writes to them propagate to the sibling cur_* and
        // direct p_mode_filter_*.set() keeps cur_* in sync. Recompute after the
        // mode params have been loaded.
        cp_cur_filter_low.bind(p_mode_filter_low);
        cp_cur_filter_low.bind(p_mode_filter_high);
        cp_cur_filter_low.bind(p_key_tone);
        cp_cur_filter_high.bind(p_mode_filter_low);
        cp_cur_filter_high.bind(p_mode_filter_high);
        cp_cur_filter_high.bind(p_key_tone);
        cp_cur_filter_bw.bind(cp_cur_filter_low);
        cp_cur_filter_bw.bind(cp_cur_filter_high);
        cp_cur_filter_shift.bind(cp_cur_filter_low);
        cp_cur_filter_shift.bind(cp_cur_filter_high);
        cp_cur_filter_low.recompute();
        cp_cur_filter_high.recompute();
        cp_cur_filter_bw.recompute();
        cp_cur_filter_shift.recompute();

        // Bind the effective squelch to both stored squelch params and the
        // current mode, then recompute from the freshly loaded values.
        cp_cur_sql.bind(p_squelch);
        cp_cur_sql.bind(p_sql_fm);
        cp_cur_sql.bind(cp_cur_mode);
        cp_cur_sql.recompute();
    }

    // Subscribe the VFO frequency observers that trigger an implicit band
    // switch when a frequency is tuned into a different band. Subscribed after
    // the initial load so the initial restore does not trigger a switch.
    vfoa_freq_obs_ = Subscription(p_band_vfoa_freq.subscribe(vfo_freq_change_cb, this));
    vfob_freq_obs_ = Subscription(p_band_vfob_freq.subscribe(vfo_freq_change_cb, this));

    // Subscribe the p_band_id observer that triggers an explicit band switch
    // when p_band_id is set. Subscribed after the initial load so the restore
    // of the persisted band does not trigger a switch.
    band_id_obs_ = Subscription(p_band_id.subscribe(switch_band_observer_cb, this));

    // Subscribe an observer that calls switch_mode() whenever the current mode
    // changes (e.g. from cp_cur_mode.set() or a VFO switch).
    switch_mode_obs_ = Subscription(cp_cur_mode.subscribe(switch_mode_observer_cb, this));

    // Normalise the CW/CWR filter pair after a mode change (a CW<->CWR switch
    // keeps the same mode group, so switch_mode() is a no-op there) and after a
    // key-tone change. Subscribed after switch_mode_obs_ so the mode params are
    // already loaded when the normalisation runs.
    cw_filter_obs_ = Subscription(cp_cur_mode.subscribe(cw_filter_obs_cb, this));
    key_tone_obs_  = Subscription(p_key_tone.subscribe(key_tone_obs_cb, this));

    cw_filter_normalize();
}

void SettingsManager::on_mode_filter_low_not_found() {
    p_mode_filter_low.set_quiet(mode_group_filter_low_default((ModeGroup)p_mode_filter_low.context_id()));
}

void SettingsManager::on_mode_filter_high_not_found() {
    p_mode_filter_high.set_quiet(mode_group_filter_high_default((ModeGroup)p_mode_filter_high.context_id()));
}

void SettingsManager::on_mode_freq_step_not_found() {
    p_mode_freq_step.set_quiet(mode_group_freq_step_default((ModeGroup)p_mode_freq_step.context_id()));
}

void SettingsManager::on_mode_zoom_not_found() {
    p_mode_zoom.set_quiet(mode_group_zoom_default((ModeGroup)p_mode_zoom.context_id()));
}

void SettingsManager::switch_band(int new_band_id, bool implicit) {
    // Re-entrancy guard: an explicit switch triggered by setting p_band_id calls
    // switch_band(implicit=false). If that happens from inside this call (the
    // implicit path sets p_band_id below, firing the observer), return early so
    // exactly one load_band_switch runs with the correct `implicit` flag.
    if (band_switch_active_) {
        return;
    }
    band_switch_active_ = true;

    // Batch the whole switch into a single notification round: every load
    // (set_quiet) and recompute below records its subject in the suppression
    // queue instead of firing callbacks one by one. The block scope ends BEFORE
    // band_switch_active_ is cleared, so the p_band_id observer deferred by the
    // suppressed set() below is caught by the re-entrancy guard instead of
    // running a second explicit switch.
    {
        NotifySuppressGuard guard;

        // Save pending writes of the current band before switching context.
        pending_writes_.flush_storage(StorageType::BAND, band_id_);

        band_id_ = new_band_id;

        // Persist the current band so a restart returns to it.
        p_band_id.set(new_band_id);

        set_band_context(band_id_);

        load_band_switch(band_id_, implicit);

        cp_fg_freq.recompute();
        cp_cur_mode.recompute();
        cp_cur_att.recompute();
        cp_cur_pre.recompute();
        cp_cur_agc.recompute();
        cp_bg_freq.recompute();
    }

    band_switch_active_ = false;
}

void SettingsManager::switch_mode(ModeGroup new_group_id) {
    // Batch the mode switch into a single notification round: the mode-param
    // loads (set_quiet) and the freq/filter recomputes below are coalesced so
    // every changed subject fires exactly one callback.
    if (new_group_id == mode_group_id_) {
        return;
    }
    NotifySuppressGuard guard;

    pending_writes_.flush_storage(StorageType::MODE, mode_group_id_);

    mode_group_id_ = new_group_id;

    set_mode_context(mode_group_id_);

    load_mode_all();

    // The mode context can affect computed parameters that depend on mode
    // (e.g. current_mode_id); recompute the fg frequency chain.
    cp_fg_freq.recompute();

    // Mode loads use set_quiet (no source notify), and the category may have
    // flipped, so recompute the filter chain explicitly. NOT bound to
    // cp_cur_mode: binding would recompute with stale filter values at the
    // moment the mode flips.
    cp_cur_filter_low.recompute();
    cp_cur_filter_high.recompute();
    cp_cur_filter_bw.recompute();
    cp_cur_filter_shift.recompute();
}

void SettingsManager::flush_all() {
    pending_writes_.flush_all();
}

void SettingsManager::flush_storage(StorageType type, int context_id) {
    pending_writes_.flush_storage(type, context_id);
}

void SettingsManager::cfg_band_vfo_copy() {
    if (p_band_current_vfo.get() == X6100_VFO_A) {
        p_band_vfob_freq.set(p_band_vfoa_freq.get());
        p_band_vfob_mode.set(p_band_vfoa_mode.get());
        p_band_vfob_agc.set(p_band_vfoa_agc.get());
        p_band_vfob_att.set(p_band_vfoa_att.get());
        p_band_vfob_pre.set(p_band_vfoa_pre.get());
    } else {
        p_band_vfoa_freq.set(p_band_vfob_freq.get());
        p_band_vfoa_mode.set(p_band_vfob_mode.get());
        p_band_vfoa_agc.set(p_band_vfob_agc.get());
        p_band_vfoa_att.set(p_band_vfob_att.get());
        p_band_vfoa_pre.set(p_band_vfob_pre.get());
    }
}

void SettingsManager::start_flush_thread() {
    if (flush_thread_running_) {
        return;
    }
    flush_thread_running_ = true;
    flush_thread_         = std::thread([this]() {
        std::unique_lock<std::mutex> lock(flush_mutex_);
        while (flush_thread_running_) {
            // Wake every 3 seconds (or on notify) and persist pending changes.
            flush_cv_.wait_for(lock, std::chrono::seconds(3), [this]() { return !flush_thread_running_; });
            if (!flush_thread_running_) {
                break;
            }
            pending_writes_.flush_all();
        }
    });
}

void SettingsManager::stop_flush_thread() {
    if (!flush_thread_running_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(flush_mutex_);
        flush_thread_running_ = false;
    }
    flush_cv_.notify_all();
    if (flush_thread_.joinable()) {
        flush_thread_.join();
    }
}

int32_t SettingsManager::fg_freq_get() {
    // Front-panel frequency = frequency of the active VFO of the current band.
    return p_band_current_vfo.get() == 0 ? p_band_vfoa_freq.get() : p_band_vfob_freq.get();
}

void SettingsManager::fg_freq_set(int32_t freq) {
    // Clamp to the nearest hardware-usable frequency before writing back, so
    // invalid frequencies never reach the VFO params.
    freq = clamp_to_valid_hw_freq(freq);
    // Write back into the active VFO's frequency param.
    if (p_band_current_vfo.get() == 0) {
        p_band_vfoa_freq.set(freq);
    } else {
        p_band_vfob_freq.set(freq);
    }
}

int32_t SettingsManager::cur_mode_get() {
    // Current mode = mode of the active VFO of the current band.
    return p_band_current_vfo.get() == 0 ? p_band_vfoa_mode.get() : p_band_vfob_mode.get();
}

void SettingsManager::cur_mode_set(int32_t mode) {
    // Write back into the active VFO's mode param.
    if (p_band_current_vfo.get() == 0) {
        p_band_vfoa_mode.set(mode);
    } else {
        p_band_vfob_mode.set(mode);
    }
}

int32_t SettingsManager::cur_att_get() {
    return p_band_current_vfo.get() == X6100_VFO_A ? p_band_vfoa_att.get() : p_band_vfob_att.get();
}

void SettingsManager::cur_att_set(int32_t att) {
    if (p_band_current_vfo.get() == X6100_VFO_A) {
        p_band_vfoa_att.set(att);
    } else {
        p_band_vfob_att.set(att);
    }
}

int32_t SettingsManager::cur_pre_get() {
    return p_band_current_vfo.get() == X6100_VFO_A ? p_band_vfoa_pre.get() : p_band_vfob_pre.get();
}

void SettingsManager::cur_pre_set(int32_t pre) {
    if (p_band_current_vfo.get() == X6100_VFO_A) {
        p_band_vfoa_pre.set(pre);
    } else {
        p_band_vfob_pre.set(pre);
    }
}

int32_t SettingsManager::cur_agc_get() {
    return p_band_current_vfo.get() == X6100_VFO_A ? p_band_vfoa_agc.get() : p_band_vfob_agc.get();
}

void SettingsManager::cur_agc_set(int32_t agc) {
    if (p_band_current_vfo.get() == X6100_VFO_A) {
        p_band_vfoa_agc.set(agc);
    } else {
        p_band_vfob_agc.set(agc);
    }
}

int32_t SettingsManager::bg_freq_get() {
    return p_band_current_vfo.get() == X6100_VFO_A ? p_band_vfob_freq.get() : p_band_vfoa_freq.get();
}

void SettingsManager::bg_freq_set(int32_t freq) {
    if (p_band_current_vfo.get() == X6100_VFO_A) {
        p_band_vfob_freq.set(freq);
    } else {
        p_band_vfoa_freq.set(freq);
    }
}

int32_t SettingsManager::clamp_to_valid_hw_freq(int32_t freq) const {
    if (is_valid_hw_freq(freq)) {
        return freq;
    }

    // Boundaries of every hardware-usable frequency range. The native VHF pair
    // comes before the transverters so a frequency halfway between them (e.g.
    // 140 MHz between 136 and 144) clamps to the VHF edge, not the transverter.
    std::array<int32_t, 8> bounds{};
    size_t                 count = 0;
    bounds[count++]              = HF_MIN_FREQ; // HF lower limit
    bounds[count++]              = HF_MAX_FREQ; // HF upper limit
    if (native_vhf_range_enabled()) {
        bounds[count++] = native_vhf_min_hz_;
        bounds[count++] = native_vhf_max_hz_;
    }
    bounds[count++] = p_transverter_0_from.get(); // transverter 0 [from, to]
    bounds[count++] = p_transverter_0_to.get();
    bounds[count++] = p_transverter_1_from.get(); // transverter 1 [from, to]
    bounds[count++] = p_transverter_1_to.get();

    int32_t nearest = bounds[0];
    int64_t best = freq > bounds[0] ? static_cast<int64_t>(freq) - bounds[0] : static_cast<int64_t>(bounds[0]) - freq;
    for (size_t i = 0; i < count; i++) {
        const int32_t b = bounds[i];
        const int64_t d = freq > b ? static_cast<int64_t>(freq) - b : static_cast<int64_t>(b) - freq;
        if (d < best) {
            best    = d;
            nearest = b;
        }
    }
    return nearest;
}

SettingsManager::FilterMode SettingsManager::filter_mode(int32_t mode) const {
    switch (mode) {
        case x6100_mode_lsb:
        case x6100_mode_lsb_dig:
        case x6100_mode_usb:
        case x6100_mode_usb_dig:
            return FilterMode::SSB;
        case x6100_mode_am:
        case x6100_mode_sam:
            return FilterMode::AM;
        case x6100_mode_nfm:
            return FilterMode::FM;
        case x6100_mode_wfm:
            return FilterMode::WFM;
        case x6100_mode_cw:
        case x6100_mode_cwr:
            return FilterMode::CW;
        default:
            return FilterMode::SSB;
    }
}

int32_t SettingsManager::filter_low_validate(int32_t v) {
    switch (p_mode_filter_low.context_id()) {
        case MODE_GROUP_CW: {
            // Signed lower edge: strictly below 0, at least 50 Hz from 0. In CW
            // the key-tone shift also requires key_tone + low > 150.
            int32_t min_low = kFilterEdgeMin;
            if (cp_cur_mode.get() == x6100_mode_cw) {
                min_low = std::max(min_low, kCwDcGuardHz - p_key_tone.get() + 1);
            }
            return clip(v, min_low, -50);
        }
        case MODE_GROUP_AM:
        case MODE_GROUP_FM:
        case MODE_GROUP_WFM:
            return 0;
    }
    int high = p_mode_filter_high.get();
    int hi    = high - 1;
    if (hi < 0) {
        hi = 0;
    }
    return clip(v, 0, hi);
}

int32_t SettingsManager::filter_high_validate(int32_t v) {
    switch (p_mode_filter_high.context_id()) {
        case MODE_GROUP_CW: {
            // Signed upper edge: strictly above 0, at least 50 Hz from 0. In CWR
            // the key-tone shift also requires key_tone - high > 150.
            int32_t max_high = kFilterEdgeMax;
            if (cp_cur_mode.get() == x6100_mode_cwr) {
                max_high = std::min(max_high, p_key_tone.get() - kCwDcGuardHz - 1);
            }
            return clip(v, 50, max_high);
        }
        case MODE_GROUP_WFM:
            return 90000;
        case MODE_GROUP_FM: {
            static const int32_t allowed[] = {3500, 5000, 7500};
            for (const int32_t a : allowed) {
                if (v == a) {
                    return a;
                }
            }
            const int32_t cur = p_mode_filter_high.get();
            int           ci  = 0;
            for (int i = 1; i < 3; i++) {
                if (std::abs(cur - allowed[i]) < std::abs(cur - allowed[ci])) {
                    ci = i;
                }
            }
            if (v > cur) {
                return allowed[std::min(ci + 1, 2)];
            }
            if (v < cur) {
                return allowed[std::max(ci - 1, 0)];
            }
            return allowed[ci];
        }
        default: {
            int low = clip(p_mode_filter_low.get(), 0, 5999);
            return clip(v, low + 1, 6000);
        }
    }
}

int32_t SettingsManager::zoom_validate(int32_t v) {
    uint32_t v_u = std::max(static_cast<uint32_t>(v), 1u);
    int p = 31 - __builtin_clz(v_u);
    int max_exp = 3;
    // WFM spans less than 192 kHz cannot be demodulated: fft_dec is 0 or 1 only.
    if (p_mode_zoom.context_id() == MODE_GROUP_WFM) {
        max_exp = 1;
    } else if (p_mode_zoom.context_id() == MODE_GROUP_CW) {
        // Past the fft_dec limit CW narrows further through fft_zoom_cw (0..3).
        max_exp = 6;
    }
    p = std::min(p, max_exp);
    return 1 << p;
}

int32_t SettingsManager::cur_filter_low_compute() {
    // Current mode category drives the edge mapping. The filter params are
    // MODE-scoped to cp_cur_mode.get() (matches mode_id_ at steady state).
    switch (filter_mode(cp_cur_mode.get())) {
        case FilterMode::AM:
        case FilterMode::FM:
        case FilterMode::WFM:
            return 0;
        case FilterMode::CW:
        case FilterMode::SSB:
        default:
            // CW and SSB both store the lower edge directly (signed for CW).
            return p_mode_filter_low.get();
    }
}

int32_t SettingsManager::cur_filter_high_compute() {
    // CW and SSB store the upper edge directly (signed for CW); AM/FM/WFM
    // store the edge in filter_high too.
    return p_mode_filter_high.get();
}

int32_t SettingsManager::cur_filter_bw_compute() {
    return cp_cur_filter_high.get() - cp_cur_filter_low.get();
}

int32_t SettingsManager::cur_filter_shift_compute() {
    return (cp_cur_filter_low.get() + cp_cur_filter_high.get()) / 2;
}

void SettingsManager::cur_filter_low_reverse(int32_t v) {
    switch (filter_mode(cp_cur_mode.get())) {
        case FilterMode::AM:
        case FilterMode::FM:
        case FilterMode::WFM:
            // no-op: low is always 0 for AM/FM/WFM.
            break;
        case FilterMode::CW:
        case FilterMode::SSB:
        default:
            p_mode_filter_low.set(v);
            break;
    }
}

void SettingsManager::cur_filter_high_reverse(int32_t v) {
    p_mode_filter_high.set(v);
}

void SettingsManager::cur_filter_shift_reverse(int32_t v) {
    if (filter_mode(cp_cur_mode.get()) != FilterMode::CW) {
        return;
    }
    const int32_t bw = p_mode_filter_high.get() - p_mode_filter_low.get();
    int32_t       min_center;
    int32_t       max_center;
    cw_filter_center_bounds(bw, min_center, max_center);
    const int32_t new_low = clip(v, min_center, max_center) - bw / 2;
    p_mode_filter_low.set(new_low);
    p_mode_filter_high.set(new_low + bw);
    cw_filter_normalize();
}

void SettingsManager::cur_filter_bw_reverse(int32_t v) {
    switch (filter_mode(cp_cur_mode.get())) {
        case FilterMode::AM:
        case FilterMode::FM:
        case FilterMode::WFM:
            // bw == filter_high in AM/FM/WFM (low is 0).
            p_mode_filter_high.set(clip(v, 10, 6000));
            break;
        case FilterMode::SSB:
            {
                v = clip(v, 10, 6000);
                const int32_t mid  = (p_mode_filter_low.get() + p_mode_filter_high.get()) / 2;
                int32_t       low  = mid - v / 2;
                int32_t       high = mid + v / 2;
                if (low < 0) {
                    low  = 0;
                    high = v;
                }
                p_mode_filter_low.set(low);
                p_mode_filter_high.set(high);
                break;
            }
        case FilterMode::CW:
            {
                // Keep the centre, re-symmetrise the signed pair about it while
                // 0 stays between the edges and the DC rule holds; the centre is
                // bounded by the width, then cw_filter_normalize is a no-op.
                v = clip(v, 100, kFilterEdgeMax - kFilterEdgeMin);
                int32_t       min_center;
                int32_t       max_center;
                cw_filter_center_bounds(v, min_center, max_center);
                const int32_t center =
                    clip((p_mode_filter_low.get() + p_mode_filter_high.get()) / 2, min_center, max_center);
                const int32_t low = center - v / 2;
                p_mode_filter_low.set(low);
                p_mode_filter_high.set(low + v);
                cw_filter_normalize();
                break;
            }
    }
}

void SettingsManager::cw_filter_center_bounds(int32_t bw, int32_t &min_center, int32_t &max_center) const {
    const int32_t key_tone = p_key_tone.get();
    int32_t       low_min  = kFilterEdgeMin;
    int32_t       high_max = kFilterEdgeMax;
    if (cp_cur_mode.get() == x6100_mode_cw) {
        low_min = std::max(low_min, kCwDcGuardHz - key_tone + 1);
    } else if (cp_cur_mode.get() == x6100_mode_cwr) {
        high_max = std::min(high_max, key_tone - kCwDcGuardHz - 1);
    }
    min_center = std::max(low_min, 50 - bw) + bw / 2;
    max_center = std::min(-50, high_max - bw) + bw / 2;
}

void SettingsManager::cw_filter_normalize() {
    if (filter_mode(cp_cur_mode.get()) != FilterMode::CW) {
        return;
    }
    const int32_t low  = p_mode_filter_low.get();
    const int32_t high = p_mode_filter_high.get();
    if (low >= 0 || high <= 0) {
        return;
    }
    const int32_t key_tone = p_key_tone.get();
    int32_t       delta    = 0;

    if (cp_cur_mode.get() == x6100_mode_cw) {
        // Shifted up by key_tone: the lowest audio edge must clear DC.
        const int32_t min_low = kCwDcGuardHz - key_tone + 1;
        if (low < min_low) {
            delta = min_low - low;
        }
        if (high + delta > kFilterEdgeMax) {
            delta = kFilterEdgeMax - high;
        }
    } else {
        // CWR: shifted down by key_tone, the highest audio edge must clear DC.
        const int32_t max_high = key_tone - kCwDcGuardHz - 1;
        if (high > max_high) {
            delta = max_high - high;
        }
        if (low + delta < kFilterEdgeMin) {
            delta = kFilterEdgeMin - low;
        }
    }

    if (delta != 0) {
        p_mode_filter_low.set(low + delta);
        p_mode_filter_high.set(high + delta);
    }
}

void SettingsManager::cw_filter_obs_cb(Subject * /*subj*/, void *user_data) {
    static_cast<SettingsManager *>(user_data)->cw_filter_normalize();
}

void SettingsManager::key_tone_obs_cb(Subject * /*subj*/, void *user_data) {
    static_cast<SettingsManager *>(user_data)->cw_filter_normalize();
}


int32_t SettingsManager::cur_sql_compute() {
    switch (filter_mode(cp_cur_mode.get())) {
        case FilterMode::FM:
        case FilterMode::WFM:
            return p_sql_fm.get();
        default:
            return p_squelch.get();
    }
}

void SettingsManager::cur_sql_reverse(int32_t v) {
    switch (filter_mode(cp_cur_mode.get())) {
        case FilterMode::FM:
        case FilterMode::WFM:
            p_sql_fm.set(v);
            break;
        default:
            p_squelch.set(v);
            break;
    }
}

void SettingsManager::switch_mode_observer_cb(Subject * /*subj*/, void *user_data) {
    // Whenever the current mode changes, switch the mode context so the
    // MODE-scoped params track the active VFO's mode. switch_mode() only loads
    // MODE params (set_quiet) and recomputes cp_fg_freq, never cp_cur_mode, so
    // this does not recurse.
    SettingsManager *mgr = static_cast<SettingsManager *>(user_data);
    auto group = mode_group((x6100_mode_t)mgr->cp_cur_mode.get());
    mgr->switch_mode(group);
}

void SettingsManager::vfo_freq_change_cb(Subject *subj, void *user_data) {
    // Whenever a VFO frequency changes, check whether it landed in a different
    // band. If so, switch bands implicitly: the frequency that caused the
    // switch is preserved (it was just tuned), and the new band's mode/att/pre/
    // agc are loaded. Triggered from both cp_fg_freq.set() (via fg_freq_set ->
    // active VFO freq .set()) and direct p_band_vfo*_freq.set().
    SettingsManager   *mgr       = static_cast<SettingsManager *>(user_data);
    auto              *freq_subj = static_cast<SubjectT<int32_t> *>(subj);
    const int32_t      freq      = freq_subj->get();
    BandInfoLoadResult result    = BandsTable::get_by_freq(static_cast<uint32_t>(freq));
    if (result.rc == SUCCESS && result.value.id != mgr->band_id_) {
        mgr->switch_band(result.value.id, true);
    }
}

void SettingsManager::switch_band_observer_cb(Subject * /*subj*/, void *user_data) {
    // Whenever p_band_id changes, switch bands explicitly (implicit=false): the
    // caller set p_band_id to select a new band. The active VFO reference and
    // both VFO frequencies are loaded from the new band. switch_band() sets
    // p_band_id to the same value (no-op), and the re-entrancy guard prevents a
    // nested switch when this fires from the implicit path.
    SettingsManager *mgr = static_cast<SettingsManager *>(user_data);
    mgr->switch_band(mgr->p_band_id.get(), false);
}

ModeGroup SettingsManager::mode_group(x6100_mode_t mode) {
    switch (mode) {
        case x6100_mode_lsb:
        case x6100_mode_usb:
            return MODE_GROUP_SSB;

        case x6100_mode_lsb_dig:
        case x6100_mode_usb_dig:
            return MODE_GROUP_DIGI;

        case x6100_mode_cw:
        case x6100_mode_cwr:
            return MODE_GROUP_CW;

        case x6100_mode_sam:
            return MODE_GROUP_AM;

        default:
            return static_cast<ModeGroup>(mode);
    }
}

int32_t SettingsManager::mode_group_filter_low_default(ModeGroup group) {
    switch (group) {
        case MODE_GROUP_SSB:
        case MODE_GROUP_DIGI:
            return 50;
        case MODE_GROUP_CW:
            // Signed lower edge, 500 Hz-wide pair symmetric about 0.
            return -250;

        default:
            return 0;
    }
}

int32_t SettingsManager::mode_group_filter_high_default(ModeGroup group) {
    switch (group) {
        case MODE_GROUP_SSB:
        case MODE_GROUP_DIGI:
            return 2950;
        case MODE_GROUP_CW:
            // Signed upper edge, 500 Hz-wide pair symmetric about 0.
            return 250;
        case MODE_GROUP_FM:
            return 3500;
        case MODE_GROUP_WFM:
            return 45000;
        default:
            return 4000;
    }
}

int32_t SettingsManager::mode_group_freq_step_default(ModeGroup group) {
    switch (group) {
        case MODE_GROUP_SSB:
        case MODE_GROUP_DIGI:
            return 500;
        case MODE_GROUP_CW:
            return 10;
        default:
            return 1000;
    }
}

int32_t SettingsManager::mode_group_zoom_default(ModeGroup group) {
    switch (group) {
        case MODE_GROUP_SSB:
        case MODE_GROUP_DIGI:
        case MODE_GROUP_AM:
        case MODE_GROUP_FM:
            return 4;
        case MODE_GROUP_CW:
            return 16;
        default:
            return 1;
    }
}

void SettingsManager::set_band_context(int band_id) {
    // Unified band registry now includes p_band_dac_offset (float), so the
    // explicit set_context_id call is no longer needed.
    for (ParamBase *p : band_params_) {
        p->set_context_id(band_id);
    }
    // The four VFO params are not in the generic registry (see load_band_vfo),
    // but they still need the band context so their deferred writes target the
    // right band.
    p_band_vfoa_freq.set_context_id(band_id);
    p_band_vfob_freq.set_context_id(band_id);
    p_band_vfoa_mode.set_context_id(band_id);
    p_band_vfob_mode.set_context_id(band_id);
    p_band_vfoa_att.set_context_id(band_id);
    p_band_vfob_att.set_context_id(band_id);
    p_band_vfoa_pre.set_context_id(band_id);
    p_band_vfob_pre.set_context_id(band_id);
    p_band_vfoa_agc.set_context_id(band_id);
    p_band_vfob_agc.set_context_id(band_id);
}

void SettingsManager::set_mode_context(int mode_id) {
    for (ParamBase *p : mode_params_) {
        p->set_context_id(mode_id);
    }
}

void SettingsManager::load_band_all(int band_id) {
    for (ParamBase *p : band_params_) {
        p->load(band_id);
    }

    // VFO params are handled in explicit order (restore/clamp with sibling
    // dependency). Initial full load restores nothing (no implicit skip).
    load_band_vfo(band_id, false);
}

void SettingsManager::load_mode_all() {
    for (ParamBase *p : mode_params_) {
        p->load(p->context_id());
    }
}

void SettingsManager::load_band_switch(int new_band_id, bool implicit) {
    // A switch never reloads current_vfo (the active VFO reference stays). The
    // generic registry holds current_vfo + if_shift + dac_offset; this loop
    // loads if_shift and dac_offset, skipping current_vfo. The VFO params
    // (and the implicit active-VFO skip) are handled by load_band_vfo.
    for (ParamBase *p : band_params_) {
        if (p == &p_band_current_vfo) {
            continue;
        }
        p->load(new_band_id);
    }
    load_band_vfo(new_band_id, implicit);
}

void SettingsManager::load_band_vfo(int band_id, bool implicit) {
    const int active_vfo = p_band_current_vfo.get();

    // BandInfo drives the clamp/restore rules. A missing or undefined band
    // disables clamping; vfoa_freq then falls back to a default restore.
    const int32_t      default_freq = 12000000;
    BandInfoLoadResult band         = BandsTable::get_by_id(band_id);
    const bool         have_band    = (band.rc == SUCCESS) && (band.value.id != BAND_UNDEFINED);

    // On an implicit switch only the active VFO's FREQUENCY is preserved (the
    // value that caused the switch); its mode/att/pre/agc are still loaded from
    // the new band, exactly like the inactive VFO.

    // VFOA frequency: skipped on implicit switch when VFOA is the active VFO.
    if (!(implicit && active_vfo == X6100_VFO_A)) {
        // vfoa_freq: NOT_FOUND -> band start (or the default); an out-of-range
        // loaded value is clamped to the band start.
        int rc = p_band_vfoa_freq.load(band_id);
        if (rc == NOT_FOUND) {
            p_band_vfoa_freq.set_quiet(have_band ? static_cast<int32_t>(band.value.start_freq) : default_freq);
        } else if (rc == SUCCESS && have_band) {
            const int32_t freq = p_band_vfoa_freq.get();
            if (freq < static_cast<int32_t>(band.value.start_freq) ||
                freq > static_cast<int32_t>(band.value.stop_freq)) {
                p_band_vfoa_freq.set_quiet(clamp_to_valid_hw_freq(freq));
            }
        }
    }

    // VFOA mode/att/pre/agc: always loaded.
    {
        int rc = p_band_vfoa_mode.load(band_id);
        if (rc != SUCCESS) {
            p_band_vfoa_mode.set_quiet(resolve_default_mode(p_band_vfoa_freq.get()));
        }
    }
    {
        int rc;
        rc = p_band_vfoa_att.load(band_id);
        (void)rc;
        rc = p_band_vfoa_pre.load(band_id);
        (void)rc;
        rc = p_band_vfoa_agc.load(band_id);
        (void)rc;
    }

    // VFOB frequency: skipped on implicit switch when VFOB is the active VFO.
    if (!(implicit && active_vfo == X6100_VFO_B)) {
        // vfob_freq: copies the current vfoa_freq when absent; clamped like
        // vfoa_freq when loaded.
        int rc = p_band_vfob_freq.load(band_id);
        if (rc == NOT_FOUND) {
            p_band_vfob_freq.set_quiet(p_band_vfoa_freq.get());
        } else if (rc == SUCCESS && have_band) {
            const int32_t freq = p_band_vfob_freq.get();
            if (freq < static_cast<int32_t>(band.value.start_freq) ||
                freq > static_cast<int32_t>(band.value.stop_freq)) {
                p_band_vfob_freq.set_quiet(clamp_to_valid_hw_freq(freq));
            }
        }
    }

    // VFOB mode/att/pre/agc: always loaded; fall back to the VFOA value when
    // absent (mode copied, att/pre/agc copied on NOT_FOUND).
    {
        int rc = p_band_vfob_mode.load(band_id);
        if (rc != SUCCESS) {
            p_band_vfob_mode.set_quiet(p_band_vfoa_mode.get());
        }
    }
    {
        int rc;
        rc = p_band_vfob_att.load(band_id);
        if (rc == NOT_FOUND) {
            p_band_vfob_att.set_quiet(p_band_vfoa_att.get());
        }
        rc = p_band_vfob_pre.load(band_id);
        if (rc == NOT_FOUND) {
            p_band_vfob_pre.set_quiet(p_band_vfoa_pre.get());
        }
        rc = p_band_vfob_agc.load(band_id);
        if (rc == NOT_FOUND) {
            p_band_vfob_agc.set_quiet(p_band_vfoa_agc.get());
        }
    }
}

int32_t SettingsManager::resolve_default_mode(int32_t freq) {
    return freq < 10000000 ? x6100_mode_lsb : x6100_mode_usb;
}

std::string SettingsManager::make_default_encoder_bind() {
    std::string s(CTRL_FAST_ACCESS_LAST, static_cast<char>(ENCODER_BIND_NONE));

    s[CTRL_VOL]         = static_cast<char>(ENCODER_BIND_VOL);
    s[CTRL_RFG]         = static_cast<char>(ENCODER_BIND_VOL);
    s[CTRL_FILTER_LOW]  = static_cast<char>(ENCODER_BIND_VOL);
    s[CTRL_FILTER_HIGH] = static_cast<char>(ENCODER_BIND_VOL);
    s[CTRL_PWR]         = static_cast<char>(ENCODER_BIND_VOL);
    s[CTRL_HMIC]        = static_cast<char>(ENCODER_BIND_VOL);

    s[CTRL_SPECTRUM_FACTOR] = static_cast<char>(ENCODER_BIND_MFK);
    s[CTRL_DNF]             = static_cast<char>(ENCODER_BIND_MFK);
    s[CTRL_AGC_THRESHOLD]   = static_cast<char>(ENCODER_BIND_MFK);
    s[CTRL_CW_FILTER_SHIFT] = static_cast<char>(ENCODER_BIND_MFK);

    return s;
}

std::string SettingsManager::encoder_bind_validate(const std::string &val) {
    std::string result = val;
    if (result.size() != static_cast<size_t>(CTRL_FAST_ACCESS_LAST))
        result.resize(CTRL_FAST_ACCESS_LAST, static_cast<char>(ENCODER_BIND_NONE));
    return result;
}

