// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "locale_formats.h"

#include "core/locale_code.h"
#include "display_format.h"
#include "format_utils.h"
#include "lvgl.h"
#include "region_defaults.h"

#include <spdlog/spdlog.h>

#include <array>
#include <clocale>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>

namespace helix::locale {

// Cached locale state
static bool s_use_system_locale = false;
static std::string s_current_lang = "en";

// Language code → POSIX locale name
static const std::unordered_map<std::string, const char*> k_locale_map = {
    {"en", "en_US.UTF-8"}, {"de", "de_DE.UTF-8"}, {"fr", "fr_FR.UTF-8"}, {"es", "es_ES.UTF-8"},
    {"ru", "ru_RU.UTF-8"}, {"pt", "pt_BR.UTF-8"}, {"it", "it_IT.UTF-8"}, {"zh", "zh_CN.UTF-8"},
    {"ja", "ja_JP.UTF-8"}, {"ko", "ko_KR.UTF-8"}, {"pl", "pl_PL.UTF-8"}, {"tr", "tr_TR.UTF-8"},
    {"nl", "nl_NL.UTF-8"}, {"uk", "uk_UA.UTF-8"}, {"sv", "sv_SE.UTF-8"},
};

// Fallback translation tables

// Day abbreviations indexed by tm_wday (0 = Sunday)
static const std::unordered_map<std::string, std::array<const char*, 7>> k_day_abbr = {
    {"en", {{"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"}}},
    {"de", {{"So.", "Mo.", "Di.", "Mi.", "Do.", "Fr.", "Sa."}}},
    {"fr", {{"dim.", "lun.", "mar.", "mer.", "jeu.", "ven.", "sam."}}},
    {"es", {{"dom.", "lun.", "mar.", "mié.", "jue.", "vie.", "sáb."}}},
    {"ru", {{u8"вс", u8"пн", u8"вт", u8"ср", u8"чт", u8"пт", u8"сб"}}},
    {"pt", {{"dom.", "seg.", "ter.", "qua.", "qui.", "sex.", "sáb."}}},
    {"it", {{"dom.", "lun.", "mar.", "mer.", "gio.", "ven.", "sab."}}},
    {"pl", {{"niedz.", "pon.", "wt.", u8"śr.", "czw.", u8"pt.", "sob."}}},
    {"tr", {{"Paz", "Pzt", "Sal", u8"Çar", "Per", "Cum", "Cmt"}}},
    {"nl", {{"zo", "ma", "di", "wo", "do", "vr", "za"}}},
    {"zh", {{u8"日", u8"一", u8"二", u8"三", u8"四", u8"五", u8"六"}}},
    {"ja", {{u8"日", u8"月", u8"火", u8"水", u8"木", u8"金", u8"土"}}},
    {"ko", {{u8"일", u8"월", u8"화", u8"수", u8"목", u8"금", u8"토"}}},
    {"uk", {{u8"нд", u8"пн", u8"вт", u8"ср", u8"чт", u8"пт", u8"сб"}}},
    {"sv", {{u8"sön", u8"mån", "tis", "ons", "tors", "fre", u8"lör"}}},
};

// AM/PM markers and which side of the time they sit on. A language missing here uses English.
struct MeridiemRow {
    const char* am;
    const char* pm;
    bool before_time;
};
static const std::unordered_map<std::string, MeridiemRow> k_meridiem = {
    {"en", {"AM", "PM", false}},
    {"ko", {u8"오전", u8"오후", true}},
};

// Month abbreviations indexed by tm_mon (0 = January)
static const std::unordered_map<std::string, std::array<const char*, 12>> k_month_abbr = {
    {"en", {{"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"}}},
    {"de",
     {{"Jan.", "Feb.", u8"Mär.", "Apr.", "Mai", "Jun.", "Jul.", "Aug.", "Sep.", "Okt.", "Nov.",
       "Dez."}}},
    {"fr",
     {{"janv.", u8"févr.", "mars", "avr.", "mai", "juin", "juil.", u8"août", "sept.", "oct.",
       "nov.", u8"déc."}}},
    {"es",
     {{"ene.", "feb.", "mar.", "abr.", "may.", "jun.", "jul.", "ago.", "sept.", "oct.", "nov.",
       "dic."}}},
    {"ru",
     {{u8"янв.", u8"февр.", u8"мар.", u8"апр.", u8"мая", u8"июн.", u8"июл.", u8"авг.", u8"сент.",
       u8"окт.", u8"нояб.", u8"дек."}}},
    {"pt",
     {{"jan.", "fev.", "mar.", "abr.", "mai.", "jun.", "jul.", "ago.", "set.", "out.", "nov.",
       "dez."}}},
    {"it",
     {{"gen.", "feb.", "mar.", "apr.", "mag.", "giu.", "lug.", "ago.", "set.", "ott.", "nov.",
       "dic."}}},
    {"pl",
     {{"sty", "lut", "mar", "kwi", "maj", "cze", "lip", "sie", u8"wrz", u8"paź", "lis", "gru"}}},
    {"tr",
     {{"Oca", u8"Şub", "Mar", "Nis", "May", "Haz", "Tem", u8"Ağu", "Eyl", "Eki", u8"Kas", "Ara"}}},
    {"nl", {{"jan", "feb", "mrt", "apr", "mei", "jun", "jul", "aug", "sep", "okt", "nov", "dec"}}},
    {"zh",
     {{u8"1月", u8"2月", u8"3月", u8"4月", u8"5月", u8"6月", u8"7月", u8"8月", u8"9月", u8"10月",
       u8"11月", u8"12月"}}},
    {"ja",
     {{u8"1月", u8"2月", u8"3月", u8"4月", u8"5月", u8"6月", u8"7月", u8"8月", u8"9月", u8"10月",
       u8"11月", u8"12月"}}},
    {"ko",
     {{u8"1월", u8"2월", u8"3월", u8"4월", u8"5월", u8"6월", u8"7월", u8"8월", u8"9월", u8"10월",
       u8"11월", u8"12월"}}},
    {"uk",
     {{u8"січ.", u8"лют.", u8"бер.", u8"квіт.", u8"трав.", u8"черв.", u8"лип.", u8"серп.", u8"вер.",
       u8"жовт.", u8"лист.", u8"груд."}}},
    {"sv",
     {{"jan.", "feb.", "mars", "apr.", "maj", "juni", "juli", "aug.", "sep.", "okt.", "nov.",
       "dec."}}},
};

// Full month names indexed by tm_mon, in the form a long date uses (Russian, Polish and Ukrainian
// take the genitive). Chinese, Japanese and Korean long dates are numeric and need none.
static const std::unordered_map<std::string, std::array<const char*, 12>> k_month_full = {
    {"en",
     {{"January", "February", "March", "April", "May", "June", "July", "August", "September",
       "October", "November", "December"}}},
    {"de",
     {{"Januar", "Februar", u8"März", "April", "Mai", "Juni", "Juli", "August", "September",
       "Oktober", "November", "Dezember"}}},
    {"fr",
     {{"janvier", u8"février", "mars", "avril", "mai", "juin", "juillet", u8"août", "septembre",
       "octobre", "novembre", u8"décembre"}}},
    {"es",
     {{"enero", "febrero", "marzo", "abril", "mayo", "junio", "julio", "agosto", "septiembre",
       "octubre", "noviembre", "diciembre"}}},
    {"it",
     {{"gennaio", "febbraio", "marzo", "aprile", "maggio", "giugno", "luglio", "agosto",
       "settembre", "ottobre", "novembre", "dicembre"}}},
    {"pt",
     {{"janeiro", "fevereiro", u8"março", "abril", "maio", "junho", "julho", "agosto", "setembro",
       "outubro", "novembro", "dezembro"}}},
    {"pl",
     {{u8"stycznia", u8"lutego", u8"marca", u8"kwietnia", u8"maja", u8"czerwca", u8"lipca",
       u8"sierpnia", u8"września", u8"października", u8"listopada", u8"grudnia"}}},
    {"tr",
     {{u8"Ocak", u8"Şubat", u8"Mart", u8"Nisan", u8"Mayıs", u8"Haziran", u8"Temmuz", u8"Ağustos",
       u8"Eylül", u8"Ekim", u8"Kasım", u8"Aralık"}}},
    {"nl",
     {{"januari", "februari", "maart", "april", "mei", "juni", "juli", "augustus", "september",
       "oktober", "november", "december"}}},
    {"ru",
     {{u8"января", u8"февраля", u8"марта", u8"апреля", u8"мая", u8"июня", u8"июля", u8"августа",
       u8"сентября", u8"октября", u8"ноября", u8"декабря"}}},
    {"uk",
     {{u8"січня", u8"лютого", u8"березня", u8"квітня", u8"травня", u8"червня", u8"липня",
       u8"серпня", u8"вересня", u8"жовтня", u8"листопада", u8"грудня"}}},
    {"sv",
     {{"januari", "februari", "mars", "april", "maj", "juni", "juli", "augusti", "september",
       "oktober", "november", "december"}}},
};

// Full weekday names indexed by tm_wday (0 = Sunday)
static const std::unordered_map<std::string, std::array<const char*, 7>> k_day_full = {
    {"en", {{"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"}}},
    {"de", {{"Sonntag", "Montag", "Dienstag", "Mittwoch", "Donnerstag", "Freitag", "Samstag"}}},
    {"fr", {{"dimanche", "lundi", "mardi", "mercredi", "jeudi", "vendredi", "samedi"}}},
    {"es", {{"domingo", "lunes", "martes", u8"miércoles", "jueves", "viernes", u8"sábado"}}},
    {"it",
     {{"domenica", u8"lunedì", u8"martedì", u8"mercoledì", u8"giovedì", u8"venerdì", "sabato"}}},
    {"pt",
     {{"domingo", "segunda-feira", u8"terça-feira", "quarta-feira", "quinta-feira", "sexta-feira",
       u8"sábado"}}},
    {"ru",
     {{u8"воскресенье", u8"понедельник", u8"вторник", u8"среда", u8"четверг", u8"пятница",
       u8"суббота"}}},
    {"pl",
     {{u8"niedziela", u8"poniedziałek", u8"wtorek", u8"środa", u8"czwartek", u8"piątek",
       u8"sobota"}}},
    {"tr", {{"Pazar", "Pazartesi", u8"Salı", u8"Çarşamba", u8"Perşembe", "Cuma", "Cumartesi"}}},
    {"nl", {{"zondag", "maandag", "dinsdag", "woensdag", "donderdag", "vrijdag", "zaterdag"}}},
    {"zh", {{u8"星期日", u8"星期一", u8"星期二", u8"星期三", u8"星期四", u8"星期五", u8"星期六"}}},
    {"ja", {{u8"日曜日", u8"月曜日", u8"火曜日", u8"水曜日", u8"木曜日", u8"金曜日", u8"土曜日"}}},
    {"ko", {{u8"일요일", u8"월요일", u8"화요일", u8"수요일", u8"목요일", u8"금요일", u8"토요일"}}},
    {"uk",
     {{u8"неділя", u8"понеділок", u8"вівторок", u8"середа", u8"четвер", u8"п’ятниця", u8"субота"}}},
    {"sv", {{u8"söndag", u8"måndag", "tisdag", "onsdag", "torsdag", "fredag", u8"lördag"}}},
};

// Format pattern groups

enum class DatePatternGroup {
    EN,         // "{day}, {mon} {dd}"  (month first)
    DE,         // "{day}, {dd}. {mon}" (day first, German)
    ROMANCE_RU, // "{day}, {dd} {mon}"  (day first)
    CJK,        // "{mm}/{dd} ({day})"  (year first)
};

enum class ModifiedDatePatternGroup {
    EN,         // "{mon} {dd}"
    DE,         // "{dd}. {mon}"
    ROMANCE_RU, // "{dd} {mon}"
    CJK,        // "{mm}/{dd}"
};

// The user's date order picks the arrangement; the language only supplies the
// names and its own flourishes within it (German's "28. Feb.", the "de" of
// Spanish and Portuguese, CJK numerals for a year-first date).
static DatePatternGroup get_date_pattern(const std::string& lang) {
    // Dates are formatted off the main thread too, so this reads only the atomic
    // saved order; unsaved, the order is the language this module formats in.
    const std::optional<DateFormat> saved = saved_date_format();
    const DateFormat order = saved ? *saved : default_date_format_for_language(lang);
    switch (order) {
    case DateFormat::MDY:
        return DatePatternGroup::EN;
    case DateFormat::YMD:
        return DatePatternGroup::CJK;
    case DateFormat::DMY:
        break;
    }
    return locale_base_language(lang) == "de" ? DatePatternGroup::DE : DatePatternGroup::ROMANCE_RU;
}

static ModifiedDatePatternGroup get_modified_date_pattern(const std::string& lang) {
    switch (get_date_pattern(lang)) {
    case DatePatternGroup::EN:
        return ModifiedDatePatternGroup::EN;
    case DatePatternGroup::DE:
        return ModifiedDatePatternGroup::DE;
    case DatePatternGroup::ROMANCE_RU:
        return ModifiedDatePatternGroup::ROMANCE_RU;
    case DatePatternGroup::CJK:
        break;
    }
    return ModifiedDatePatternGroup::CJK;
}

// Helpers to get day/month name (system locale or fallback)

/// A localized name: the system locale's strftime `format` when it is active, else the
/// active language's fallback table (English when it has none), `index` clamped to the table.
template <size_t N>
static std::string
localized_name(const struct tm* tm_info, const char* format,
               const std::unordered_map<std::string, std::array<const char*, N>>& table,
               int index) {
    if (s_use_system_locale) {
        char buf[64];
        strftime(buf, sizeof(buf), format, tm_info);
        return buf;
    }
    auto it = table.find(s_current_lang);
    if (it == table.end()) {
        it = table.find(std::string(locale_base_language(s_current_lang)));
    }
    if (it == table.end()) {
        it = table.find("en");
    }
    if (index < 0 || index >= static_cast<int>(N)) {
        index = 0;
    }
    return it->second[static_cast<size_t>(index)];
}

static const MeridiemRow& meridiem_row() {
    auto it = k_meridiem.find(s_current_lang);
    if (it == k_meridiem.end()) {
        it = k_meridiem.find(std::string(locale_base_language(s_current_lang)));
    }
    if (it == k_meridiem.end()) {
        it = k_meridiem.find("en");
    }
    return it->second;
}

static std::string get_day_name(const struct tm* tm_info) {
    return localized_name(tm_info, "%a", k_day_abbr, tm_info->tm_wday);
}

static std::string get_month_name(const struct tm* tm_info) {
    return localized_name(tm_info, "%b", k_month_abbr, tm_info->tm_mon);
}

static std::string get_month_full_name(const struct tm* tm_info) {
    return localized_name(tm_info, "%B", k_month_full, tm_info->tm_mon);
}

static std::string get_day_full_name(const struct tm* tm_info) {
    return localized_name(tm_info, "%A", k_day_full, tm_info->tm_wday);
}

// Public API

std::string locale_current_language() {
    return s_current_lang;
}

bool locale_uses_system_locale() {
    return s_use_system_locale;
}

namespace {
std::map<uint64_t, std::function<void(const std::string&)>>& language_listeners() {
    static std::map<uint64_t, std::function<void(const std::string&)>> s;
    return s;
}
} // namespace

uint64_t locale_add_language_listener(std::function<void(const std::string&)> fn) {
    static uint64_t next_id = 1;
    language_listeners()[next_id] = std::move(fn);
    return next_id++;
}

void locale_remove_language_listener(uint64_t id) {
    language_listeners().erase(id);
}

namespace {
void apply_locale(const std::string& lang_code) {
    helix::format::set_translator(lv_translation_get);
    s_current_lang = lang_code;
    s_use_system_locale = false;

    // English, and any regional English, works fine with C locale strftime. A language set
    // earlier may have left LC_TIME on its own locale, whose %p is empty in most of them.
    const std::string base(locale_base_language(lang_code));
    if (base == "en") {
        std::setlocale(LC_TIME, "C");
        spdlog::debug("locale: language='{}', using C locale (English default)", lang_code);
        return;
    }

    auto it = k_locale_map.find(lang_code);
    if (it == k_locale_map.end()) {
        it = k_locale_map.find(base);
    }
    if (it == k_locale_map.end()) {
        spdlog::warn("locale: unknown language '{}', falling back to tables", lang_code);
        return;
    }

    const char* result = std::setlocale(LC_TIME, it->second);
    if (!result) {
        spdlog::info("locale: setlocale(LC_TIME, '{}') failed, using fallback tables", it->second);
        return;
    }

    // Probe: format a known Monday to see if locale is working
    struct tm probe = {};
    probe.tm_wday = 1;   // Monday
    probe.tm_mon = 0;    // January
    probe.tm_mday = 6;   // Jan 6 2025 was a Monday
    probe.tm_year = 125; // 2025

    char buf[32];
    strftime(buf, sizeof(buf), "%a", &probe);

    // If result is still "Mon", the locale didn't take effect
    if (std::strcmp(buf, "Mon") == 0) {
        spdlog::info("locale: setlocale succeeded but strftime still returns English "
                     "for lang='{}', using fallback tables",
                     lang_code);
        return;
    }

    s_use_system_locale = true;
    spdlog::info("locale: system locale active for lang='{}' (locale='{}', probe='{}' for Monday)",
                 lang_code, it->second, buf);
}
} // namespace

void locale_set_language(const std::string& lang_code) {
    apply_locale(lang_code);
    for (auto& [id, fn] : language_listeners())
        fn(lang_code);
}

std::string format_localized_meridiem(bool pm) {
    if (s_use_system_locale) {
        struct tm tm_info = {};
        tm_info.tm_hour = pm ? 12 : 0;
        char buf[64];
        strftime(buf, sizeof(buf), "%p", &tm_info);
        return buf;
    }
    const MeridiemRow& row = meridiem_row();
    return pm ? row.pm : row.am;
}

std::string format_localized_12h_time(const std::string& time, bool pm) {
    const std::string marker = format_localized_meridiem(pm);
    if (marker.empty()) {
        return time;
    }
    return meridiem_row().before_time ? marker + " " + time : time + " " + marker;
}

std::string format_localized_weekday_abbr(const struct tm* tm_info) {
    if (!tm_info) {
        return {};
    }
    return get_day_name(tm_info);
}

std::string format_localized_weekday(const struct tm* tm_info) {
    if (!tm_info) {
        return {};
    }
    return get_day_full_name(tm_info);
}

std::string format_localized_long_date(const struct tm* tm_info) {
    if (!tm_info) {
        return helix::format::UNAVAILABLE;
    }

    const int dd = tm_info->tm_mday;
    const int mm = tm_info->tm_mon + 1;
    const int yyyy = tm_info->tm_year + 1900;

    char buf[96];

    switch (get_date_pattern(s_current_lang)) {
    case DatePatternGroup::EN:
        // "October 21, 2019"
        snprintf(buf, sizeof(buf), "%s %d, %d", get_month_full_name(tm_info).c_str(), dd, yyyy);
        break;
    case DatePatternGroup::DE:
        // "21. Oktober 2019"
        snprintf(buf, sizeof(buf), "%d. %s %d", dd, get_month_full_name(tm_info).c_str(), yyyy);
        break;
    case DatePatternGroup::ROMANCE_RU:
        if (const std::string_view base = locale_base_language(s_current_lang);
            base == "es" || base == "pt") {
            // "21 de octubre de 2019"
            snprintf(buf, sizeof(buf), "%d de %s de %d", dd, get_month_full_name(tm_info).c_str(),
                     yyyy);
        } else {
            // "21 octobre 2019"
            snprintf(buf, sizeof(buf), "%d %s %d", dd, get_month_full_name(tm_info).c_str(), yyyy);
        }
        break;
    case DatePatternGroup::CJK:
        if (const std::string_view base = locale_base_language(s_current_lang);
            base == "zh" || base == "ja") {
            // "2019年10月21日"
            snprintf(buf, sizeof(buf), u8"%d年%d月%d日", yyyy, mm, dd);
        } else if (base == "ko") {
            // "2019년 10월 21일"
            snprintf(buf, sizeof(buf), u8"%d년 %d월 %d일", yyyy, mm, dd);
        } else {
            // "2019 October 21"
            snprintf(buf, sizeof(buf), "%d %s %d", yyyy, get_month_full_name(tm_info).c_str(), dd);
        }
        break;
    }

    return buf;
}

std::string format_localized_date(const struct tm* tm_info) {
    if (!tm_info) {
        return helix::format::UNAVAILABLE;
    }

    std::string day = get_day_name(tm_info);
    std::string mon = get_month_name(tm_info);
    int dd = tm_info->tm_mday;
    int mm = tm_info->tm_mon + 1;

    char buf[64];

    switch (get_date_pattern(s_current_lang)) {
    case DatePatternGroup::EN:
        // "Fri, Feb 28"
        snprintf(buf, sizeof(buf), "%s, %s %d", day.c_str(), mon.c_str(), dd);
        break;
    case DatePatternGroup::DE:
        // "Fr., 28. Feb."
        snprintf(buf, sizeof(buf), "%s, %d. %s", day.c_str(), dd, mon.c_str());
        break;
    case DatePatternGroup::ROMANCE_RU:
        // "ven., 28 févr."
        snprintf(buf, sizeof(buf), "%s, %d %s", day.c_str(), dd, mon.c_str());
        break;
    case DatePatternGroup::CJK:
        // "2/28 (金)"
        snprintf(buf, sizeof(buf), "%d/%d (%s)", mm, dd, day.c_str());
        break;
    }

    return buf;
}

std::string format_localized_month_day(const struct tm* tm_info) {
    if (!tm_info) {
        return helix::format::UNAVAILABLE;
    }

    std::string mon = get_month_name(tm_info);
    int dd = tm_info->tm_mday;
    int mm = tm_info->tm_mon + 1;

    char buf[48];

    switch (get_modified_date_pattern(s_current_lang)) {
    case ModifiedDatePatternGroup::EN:
        // "Feb 28"
        snprintf(buf, sizeof(buf), "%s %d", mon.c_str(), dd);
        break;
    case ModifiedDatePatternGroup::DE:
        // "28. Feb."
        snprintf(buf, sizeof(buf), "%d. %s", dd, mon.c_str());
        break;
    case ModifiedDatePatternGroup::ROMANCE_RU:
        // "28 févr."
        snprintf(buf, sizeof(buf), "%d %s", dd, mon.c_str());
        break;
    case ModifiedDatePatternGroup::CJK:
        // "2/28"
        snprintf(buf, sizeof(buf), "%d/%d", mm, dd);
        break;
    }

    return buf;
}

std::string format_localized_modified_date(const struct tm* tm_info) {
    if (!tm_info) {
        return helix::format::UNAVAILABLE;
    }
    return format_localized_month_day(tm_info) + " " + display_format::format_time(tm_info);
}

std::string format_localized_short_date(const struct tm* tm_info) {
    if (!tm_info) {
        return helix::format::UNAVAILABLE;
    }

    std::string mon = get_month_name(tm_info);
    int dd = tm_info->tm_mday;
    int mm = tm_info->tm_mon + 1;
    int yy = tm_info->tm_year + 1900;

    time_t now = time(nullptr);
    struct tm now_tm {};
    localtime_r(&now, &now_tm);
    bool show_year = (tm_info->tm_year != now_tm.tm_year);

    char buf[32];

    switch (get_modified_date_pattern(s_current_lang)) {
    case ModifiedDatePatternGroup::EN:
        // "Mar 09" or "Mar 09 '25"
        if (show_year)
            snprintf(buf, sizeof(buf), "%s %02d '%02d", mon.c_str(), dd, yy % 100);
        else
            snprintf(buf, sizeof(buf), "%s %02d", mon.c_str(), dd);
        break;
    case ModifiedDatePatternGroup::DE:
        // "09. Mär." or "09. Mär. '25"
        if (show_year)
            snprintf(buf, sizeof(buf), "%02d. %s '%02d", dd, mon.c_str(), yy % 100);
        else
            snprintf(buf, sizeof(buf), "%02d. %s", dd, mon.c_str());
        break;
    case ModifiedDatePatternGroup::ROMANCE_RU:
        // "09 mars" or "09 mars '25"
        if (show_year)
            snprintf(buf, sizeof(buf), "%02d %s '%02d", dd, mon.c_str(), yy % 100);
        else
            snprintf(buf, sizeof(buf), "%02d %s", dd, mon.c_str());
        break;
    case ModifiedDatePatternGroup::CJK:
        // "3/9" or "2025/3/9"
        if (show_year)
            snprintf(buf, sizeof(buf), "%d/%d/%d", yy, mm, dd);
        else
            snprintf(buf, sizeof(buf), "%d/%d", mm, dd);
        break;
    }

    return buf;
}

bool locale_default_24h(const std::string& lang_code) {
    return default_24h_clock_for_language(lang_code);
}

} // namespace helix::locale
