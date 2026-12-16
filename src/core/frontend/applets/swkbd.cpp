// Copyright 2018 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <cctype>
#ifdef __EMSCRIPTEN__
#include <cstdlib>
#include <emscripten.h>
extern "C" char* EmulatorJSShowKeyboard(const char* hint, int max_length, int password_mode);
#endif
#include "common/assert.h"
#include "common/logging/log.h"
#include "common/string_util.h"
#include "core/core.h"
#include "core/frontend/applets/swkbd.h"
#include "core/hle/service/cfg/cfg.h"

namespace Frontend {

ValidationError SoftwareKeyboard::ValidateFilters(const std::string& input) const {
    if (config.filters.prevent_digit) {
        if (std::count_if(input.begin(), input.end(),
                          [](unsigned char c) { return std::isdigit(c); }) > config.max_digits) {
            return ValidationError::MaxDigitsExceeded;
        }
    }
    if (config.filters.prevent_at) {
        if (input.find('@') != std::string::npos) {
            return ValidationError::AtSignNotAllowed;
        }
    }
    if (config.filters.prevent_percent) {
        if (input.find('%') != std::string::npos) {
            return ValidationError::PercentNotAllowed;
        }
    }
    if (config.filters.prevent_backslash) {
        if (input.find('\\') != std::string::npos) {
            return ValidationError::BackslashNotAllowed;
        }
    }
    if (config.filters.prevent_profanity) {
        // TODO: check the profanity filter
        LOG_INFO(Frontend, "App requested swkbd profanity filter, but its not implemented.");
    }
    return ValidationError::None;
}

ValidationError SoftwareKeyboard::ValidateInput(const std::string& input) const {
    ValidationError error;
    if ((error = ValidateFilters(input)) != ValidationError::None) {
        return error;
    }

    // 3DS uses UTF-16 string to test string size
    std::u16string u16input = Common::UTF8ToUTF16(input);

    if (u16input.size() > config.max_text_length) {
        return ValidationError::MaxLengthExceeded;
    }

    bool is_blank =
        std::all_of(input.begin(), input.end(), [](unsigned char c) { return std::isspace(c); });
    bool is_empty = input.empty();
    switch (config.accept_mode) {
    case AcceptedInput::FixedLength:
        if (u16input.size() != config.max_text_length) {
            return ValidationError::FixedLengthRequired;
        }
        break;
    case AcceptedInput::NotEmptyAndNotBlank:
        if (is_blank) {
            return ValidationError::BlankInputNotAllowed;
        }
        if (is_empty) {
            return ValidationError::EmptyInputNotAllowed;
        }
        break;
    case AcceptedInput::NotBlank:
        if (is_blank) {
            return ValidationError::BlankInputNotAllowed;
        }
        break;
    case AcceptedInput::NotEmpty:
        if (is_empty) {
            return ValidationError::EmptyInputNotAllowed;
        }
        break;
    case AcceptedInput::Anything:
        return ValidationError::None;
    default:
        // TODO(jroweboy): What does hardware do in this case?
        LOG_CRITICAL(Frontend, "Application requested unknown validation method. Method: {}",
                     config.accept_mode);
        UNREACHABLE();
    }

    return ValidationError::None;
}

ValidationError SoftwareKeyboard::ValidateButton(u8 button) const {
    switch (config.button_config) {
    case ButtonConfig::None:
        return ValidationError::None;
    case ButtonConfig::Single:
        if (button != 0) {
            return ValidationError::ButtonOutOfRange;
        }
        break;
    case ButtonConfig::Dual:
        if (button > 1) {
            return ValidationError::ButtonOutOfRange;
        }
        break;
    case ButtonConfig::Triple:
        if (button > 2) {
            return ValidationError::ButtonOutOfRange;
        }
        break;
    default:
        UNREACHABLE();
    }
    return ValidationError::None;
}

ValidationError SoftwareKeyboard::Finalize(const std::string& text, u8 button) {
    // Skip check when OK is not pressed
    if (button == static_cast<u8>(config.button_config)) {
        ValidationError error;
        if ((error = ValidateInput(text)) != ValidationError::None) {
            return error;
        }
        if ((error = ValidateButton(button)) != ValidationError::None) {
            return error;
        }
    }
    data = {text, button};
    data_ready = true;
    return ValidationError::None;
}

bool SoftwareKeyboard::DataReady() const {
    return data_ready;
}

const KeyboardData& SoftwareKeyboard::ReceiveData() {
    data_ready = false;
    return data;
}

DefaultKeyboard::DefaultKeyboard(Core::System& system_) : system(system_) {}

void DefaultKeyboard::Execute(const Frontend::KeyboardConfig& config_) {
    SoftwareKeyboard::Execute(config_);

#ifdef __EMSCRIPTEN__
    const std::string button0 =
        this->config.button_text.size() > 0 ? this->config.button_text[0] : std::string{};
    const std::string button1 =
        this->config.button_text.size() > 1 ? this->config.button_text[1] : std::string{};
    const std::string button2 =
        this->config.button_text.size() > 2 ? this->config.button_text[2] : std::string{};
    const int filter_mask = (this->config.filters.prevent_digit ? 1 : 0) |
                            (this->config.filters.prevent_at ? 2 : 0) |
                            (this->config.filters.prevent_percent ? 4 : 0) |
                            (this->config.filters.prevent_backslash ? 8 : 0);
    // Non-blocking host dialog: HLE::Applets::SoftwareKeyboard::Update() polls DataReady()
    // each frame without suspending the WASM stack via Asyncify.
    const int opened = EM_ASM_INT(
        {
            if (typeof Module.retromOpenSoftwareKeyboard !== "function") {
                return 0;
            }
            Module.retromOpenSoftwareKeyboard({
                hint: UTF8ToString($0),
                maxLength: $1,
                buttonConfig: $2,
                acceptMode: $3,
                multiline: !!$4,
                password: !!$5,
                maxDigits: $6,
                filterMask: $7,
                buttonText: [UTF8ToString($8), UTF8ToString($9), UTF8ToString($10)],
            });
            return 1;
        },
        this->config.hint_text.c_str(), static_cast<int>(this->config.max_text_length),
        static_cast<int>(this->config.button_config), static_cast<int>(this->config.accept_mode),
        this->config.multiline_mode ? 1 : 0, this->config.password_mode ? 1 : 0,
        static_cast<int>(this->config.max_digits), filter_mask, button0.c_str(), button1.c_str(),
        button2.c_str());
    if (opened) {
        return;
    }

    const char* hint = this->config.hint_text.empty()
                           ? "Enter text:"
                           : this->config.hint_text.c_str();
    const int max_length = static_cast<int>(this->config.max_text_length);
    char* js_result = EmulatorJSShowKeyboard(hint, max_length, this->config.password_mode ? 1 : 0);

    const bool cancelled = js_result == nullptr;
    std::string text = cancelled ? std::string{} : std::string{js_result};
    if (js_result) {
        std::free(js_result);
    }

    u8 ok_button;
    u8 cancel_button = 0;
    switch (this->config.button_config) {
    case ButtonConfig::None:
    case ButtonConfig::Single:
        ok_button = 0;
        break;
    case ButtonConfig::Dual:
        ok_button = 1;
        break;
    case ButtonConfig::Triple:
        ok_button = 2;
        break;
    default:
        UNREACHABLE();
    }
    const u8 chosen_button = cancelled ? cancel_button : ok_button;
    if (Finalize(text, chosen_button) != ValidationError::None) {
        // Guard against permanent soft-lock when ButtonConfig::Single rejects empty/cancel input.
        auto cfg = Service::CFG::GetModule(system);
        std::u16string fallback_u16 = cfg ? cfg->GetUsername() : std::u16string{};
        if (fallback_u16.empty()) {
            fallback_u16 = u"Player";
        }
        if (this->config.max_text_length > 0 && fallback_u16.size() > this->config.max_text_length) {
            fallback_u16.resize(this->config.max_text_length);
        }
        const std::string fallback = Common::UTF16ToUTF8(fallback_u16);
        if (Finalize(fallback, ok_button) != ValidationError::None) {
            data = {fallback, ok_button};
            data_ready = true;
        }
    }
#else
    auto cfg = Service::CFG::GetModule(system);
    std::string username = Common::UTF16ToUTF8(cfg->GetUsername());
    switch (this->config.button_config) {
    case ButtonConfig::None:
    case ButtonConfig::Single:
        Finalize(username, 0);
        break;
    case ButtonConfig::Dual:
        Finalize(username, 1);
        break;
    case ButtonConfig::Triple:
        Finalize(username, 2);
        break;
    default:
        UNREACHABLE();
    }
#endif
}

void DefaultKeyboard::ShowError(const std::string& error) {
    LOG_ERROR(Applet_SWKBD, "Default keyboard text is unaccepted! error: {}", error);
#ifdef __EMSCRIPTEN__
    EM_ASM(
        {
            if (typeof Module.retromShowSoftwareKeyboardError === "function") {
                Module.retromShowSoftwareKeyboardError(UTF8ToString($0));
            }
        },
        error.c_str());
#endif
}

} // namespace Frontend
