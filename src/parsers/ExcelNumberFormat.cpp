#include "parsers/ExcelNumberFormat.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace fc {

namespace {

// Supported subset (documented):
//  - Up to 4 ';'-separated sections (positive / negative / zero / text;
//    the text section is ignored for numeric values). With one section
//    a negative value uses it with an absolute value and a '-' prefix;
//    with two, section 2 formats negatives; with three, section 3
//    formats zero (an empty section renders nothing).
//  - Digit placeholders 0 (mandatory), # (optional), ? (treated as #),
//    '.' decimal point, ',' thousands grouping between placeholders
//    (trailing integer commas scale by 1000 each, as in Excel),
//    '%' (multiplies by 100 per '%', rendered in place), and
//    'E+00'/'E-00' scientific notation. Rounding is half-away-from-zero.
//    Fraction formats (# ?/?) are NOT supported (documented): the '?'
//    placeholders behave as plain digit placeholders.
//  - Quoted literals "..." (a doubled "" inside is one quote),
//    backslash-escaped literals, '_' (emits one space, skips the next
//    char) and '*' fill (skipped with its char). Bracket groups [...]
//    are dropped except elapsed-time [h]/[mm]/[ss] forms. '@' is the
//    text placeholder: a whole-section "@" (or the "@" built-in)
//    formats the value with General.
//  - Date/time codes yyyy/yy/y, m/mm/mmm/mmmm/mmmmm (month; minutes
//    when the m follows an h token or precedes an ss token), d/dd
//    (ddd/dddd weekday names also handled), h/hh (12-hour when an
//    AM/PM or A/P token is present), ss, and elapsed [h]/[m]/[s].
//    Fractional days become times of day; the value is rounded to the
//    smallest displayed unit. Negative date serials render as
//    "##########" (Excel shows hashes for them).
//  - Date serials use the Excel epoch 1899-12-30 (1904 system:
//    1904-01-01). The epoch is applied uniformly, so serials 1..59
//    (Jan/Feb 1900) are shifted by the accepted 1900 leap-year bug
//    (Excel's fictitious 1900-02-29) relative to the real calendar.

std::string lowerCopy(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string upperCopy(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return s;
}

std::string trimCopy(const std::string& s)
{
    std::size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b])) != 0) ++b;
    std::size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])) != 0) --e;
    return s.substr(b, e - b);
}

// Built-in format ids (subset). Returns nullptr for unknown ids.
const char* builtinPattern(int id)
{
    switch (id) {
    case 0: return "General";
    case 1: return "0";
    case 2: return "0.00";
    case 3: return "#,##0";
    case 4: return "#,##0.00";
    case 9: return "0%";
    case 10: return "0.00%";
    case 11: return "0.00E+00";
    case 14: return "mm-dd-yy";
    case 15: return "d-mmm-yy";
    case 16: return "d-mmm";
    case 17: return "mmm-yy";
    case 18: return "h:mm AM/PM";
    case 19: return "h:mm:ss AM/PM";
    case 20: return "h:mm";
    case 21: return "h:mm:ss";
    case 22: return "m/d/yy h:mm";
    case 37: return "#,##0 ;(#,##0)";
    case 38: return "#,##0 ;[Red](#,##0)";
    case 39: return "#,##0.00_);(#,##0.00)";
    case 40: return "#,##0.00_);[Red](#,##0.00)";
    case 44: return "$#,##0.00"; // accounting approx of _("$"* #,##0.00_)
    case 49: return "@";
    default: return nullptr;
    }
}

std::string resolvePattern(int numFmtId,
                             const std::map<int, std::string>& customFormats)
{
    const auto it = customFormats.find(numFmtId);
    if (it != customFormats.end()) {
        return it->second;
    }
    if (const char* builtin = builtinPattern(numFmtId)) {
        return builtin;
    }
    return "General";
}

// Splits on ';' outside quoted literals and [...] groups.
std::vector<std::string> splitSections(const std::string& pattern)
{
    std::vector<std::string> out;
    std::string cur;
    bool inQuotes = false;
    bool inBrackets = false;
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        const char c = pattern[i];
        if (inQuotes) {
            cur += c;
            if (c == '"') {
                if (i + 1 < pattern.size() && pattern[i + 1] == '"') {
                    cur += pattern[++i];
                } else {
                    inQuotes = false;
                }
            }
            continue;
        }
        if (inBrackets) {
            cur += c;
            if (c == ']') {
                inBrackets = false;
            }
            continue;
        }
        if (c == '"') {
            inQuotes = true;
            cur += c;
        } else if (c == '[') {
            inBrackets = true;
            cur += c;
        } else if (c == ';') {
            out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    out.push_back(cur);
    return out;
}

// Pattern text outside quotes/brackets (elapsed [h]/[m]/[s] groups are
// kept as their letters), for date detection.
std::string analyzePattern(const std::string& pattern)
{
    std::string out;
    std::size_t i = 0;
    const std::size_t n = pattern.size();
    while (i < n) {
        const char c = pattern[i];
        if (c == '"') {
            ++i;
            while (i < n) {
                if (pattern[i] == '"') {
                    if (i + 1 < n && pattern[i + 1] == '"') {
                        i += 2;
                        continue;
                    }
                    ++i;
                    break;
                }
                ++i;
            }
        } else if (c == '[') {
            const std::size_t close = pattern.find(']', i);
            if (close == std::string::npos) {
                break;
            }
            const std::string content = lowerCopy(trimCopy(pattern.substr(i + 1, close - i - 1)));
            bool elapsed = !content.empty();
            for (char ch : content) {
                if (ch != content[0] || (ch != 'h' && ch != 'm' && ch != 's')) {
                    elapsed = false;
                }
            }
            if (elapsed) {
                out += content;
            }
            i = close + 1;
        } else if (c == '\\') {
            i += (i + 1 < n) ? 2 : 1;
        } else {
            out += c;
            ++i;
        }
    }
    return out;
}

bool isDateSection(const std::string& section)
{
    const std::string a = analyzePattern(section);
    const std::string low = lowerCopy(a);
    if (low.find("am/pm") != std::string::npos || low.find("a/p") != std::string::npos) {
        return true;
    }
    if (low.find('y') != std::string::npos || low.find('d') != std::string::npos ||
        low.find('h') != std::string::npos || low.find('s') != std::string::npos) {
        return true;
    }
    if (low.find('m') != std::string::npos) {
        // Standalone month/minutes (h / AM-PM cases returned above):
        // an 'm' with no numeric digit placeholders is a month code.
        bool hasDigitPlaceholder = false;
        for (char ch : a) {
            if (ch == '0' || ch == '#' || ch == '?') {
                hasDigitPlaceholder = true;
            }
        }
        if (!hasDigitPlaceholder) {
            return true;
        }
    }
    return false;
}

std::string formatGeneral(double value)
{
    if (std::isnan(value)) {
        return "NaN";
    }
    if (std::isinf(value)) {
        return value > 0 ? "Inf" : "-Inf";
    }
    if (value == 0.0) {
        return "0";
    }
    if (std::trunc(value) == value && std::fabs(value) < 1e15) {
        char buf[40];
        std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(value));
        return buf;
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.15g", value);
    std::string s = buf;
    const double av = std::fabs(value);
    if (s.find_first_of("eE") != std::string::npos && av >= 1e-4 && av < 1e15) {
        // Avoid scientific notation for moderate magnitudes.
        std::snprintf(buf, sizeof(buf), "%.15f", value);
        s = buf;
        if (s.find('.') != std::string::npos) {
            while (!s.empty() && s.back() == '0') s.pop_back();
            if (!s.empty() && s.back() == '.') s.pop_back();
        }
        if (s.empty() || s == "-") {
            s = "0";
        }
    }
    return s;
}

std::string padLeft(std::string s, std::size_t width, char fill = '0')
{
    if (s.size() < width) {
        s.insert(0, width - s.size(), fill);
    }
    return s;
}

std::string groupThousands(const std::string& digits)
{
    std::string out;
    const std::size_t n = digits.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (i > 0 && (n - i) % 3 == 0) {
            out += ',';
        }
        out += digits[i];
    }
    return out;
}

// Formats `absValue` (already scaled by the caller for '%' / trailing
// commas via `factor`) against one digit-placeholder cluster such as
// "#,##0.00". Returns only the number itself.
std::string formatNumberCore(double absValue, double factor, const std::string& cluster)
{
    std::string intPart = cluster;
    std::string decPart;
    const std::size_t dot = cluster.find('.');
    if (dot != std::string::npos) {
        intPart = cluster.substr(0, dot);
        decPart = cluster.substr(dot + 1);
        decPart.erase(std::remove(decPart.begin(), decPart.end(), '.'), decPart.end());
    }
    // Trailing commas in the integer part scale by 1000 each (Excel).
    double scaleDivisor = 1.0;
    while (!intPart.empty() && intPart.back() == ',') {
        scaleDivisor *= 1000.0;
        intPart.pop_back();
    }
    const bool grouping = intPart.find(',') != std::string::npos;
    std::size_t minInt = 0;
    for (char ch : intPart) {
        if (ch == '0') ++minInt;
    }
    std::size_t decMax = 0;
    std::size_t minDec = 0;
    for (char ch : decPart) {
        if (ch == '0' || ch == '#' || ch == '?') {
            ++decMax;
            if (ch == '0') ++minDec;
        }
    }
    if (decMax > 30) {
        decMax = 30;
    }

    const long double scaledInput =
        static_cast<long double>(std::fabs(absValue) * factor / scaleDivisor);
    long double pow10 = 1.0L;
    for (std::size_t i = 0; i < decMax; ++i) {
        pow10 *= 10.0L;
    }
    const long double scaled = scaledInput * pow10;
    // Round half-away-from-zero (scaled >= 0 here).
    const long double rounded = std::floor(scaled + 0.5L + scaled * 1e-12L + 1e-12L);

    std::string digits;
    if (rounded <= 1.8446744073709552e19L) {
        char buf[40];
        std::snprintf(buf, sizeof(buf), "%llu",
                      static_cast<unsigned long long>(rounded));
        digits = buf;
    } else {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.0Lf", rounded);
        digits = buf;
    }
    if (digits.size() <= decMax) {
        digits = std::string(decMax + 1 - digits.size(), '0') + digits;
    }
    std::string intDigits;
    std::string fracDigits;
    if (decMax > 0) {
        intDigits = digits.substr(0, digits.size() - decMax);
        fracDigits = digits.substr(digits.size() - decMax);
    } else {
        intDigits = digits;
    }
    while (fracDigits.size() > minDec && !fracDigits.empty() && fracDigits.back() == '0') {
        fracDigits.pop_back();
    }

    std::string intOut;
    if (intDigits == "0" && minInt == 0) {
        intOut.clear(); // "#" shows no zero integer part (e.g. "#.##" -> ".5")
    } else {
        intOut = grouping ? groupThousands(intDigits) : intDigits;
        if (intOut.size() < minInt) {
            intOut = std::string(minInt - intOut.size(), '0') + intOut;
        }
    }

    if (intOut.empty() && fracDigits.empty()) {
        return "";
    }
    std::string out = intOut;
    if (!fracDigits.empty()) {
        out += '.';
        out += fracDigits;
    }
    return out;
}

struct Token {
    enum class Kind { Literal, Number, DateCode, Elapsed, At };
    Kind kind = Kind::Literal;
    std::string text;   // literal text / number cluster / AM-PM raw text
    char letter = 0;    // DateCode/Elapsed: 'y','d','h','m','s'
    int count = 0;      // run length of the date/elapsed code
    bool sci = false;   // scientific E follows the number cluster
    char sciLetter = 'E';
    bool sciPlus = true;
    int sciExpDigits = 2;
};

// Parses a quoted literal starting at pattern[i]=='"'; advances i past
// the closing quote and appends the literal text to `lit`.
void parseQuotedLiteral(const std::string& pattern, std::size_t& i, std::string& lit)
{
    const std::size_t n = pattern.size();
    ++i; // opening quote
    while (i < n) {
        if (pattern[i] == '"') {
            if (i + 1 < n && pattern[i + 1] == '"') {
                lit += '"';
                i += 2;
                continue;
            }
            ++i;
            break;
        }
        lit += pattern[i++];
    }
}

// Parses a [...] group starting at pattern[i]=='['. Returns the
// elapsed letter ('h','m','s') and run length for elapsed groups, or
// 0 when the group is dropped (colors, conditions, currency codes).
char parseBracketGroup(const std::string& pattern, std::size_t& i, int& runLen)
{
    const std::size_t n = pattern.size();
    const std::size_t close = pattern.find(']', i);
    if (close == std::string::npos) {
        i = n;
        runLen = 0;
        return 0;
    }
    const std::string content = lowerCopy(
        trimCopy(pattern.substr(i + 1, close - i - 1)));
    i = close + 1;
    runLen = static_cast<int>(content.size());
    if (!content.empty()) {
        bool elapsed = true;
        for (char ch : content) {
            if (ch != content[0] || (ch != 'h' && ch != 'm' && ch != 's')) {
                elapsed = false;
            }
        }
        if (elapsed) {
            return content[0];
        }
    }
    runLen = 0;
    return 0;
}

std::size_t countPercentOutside(const std::string& pattern)
{
    std::size_t count = 0;
    std::size_t i = 0;
    const std::size_t n = pattern.size();
    bool inQuotes = false;
    while (i < n) {
        const char c = pattern[i];
        if (inQuotes) {
            if (c == '"') {
                if (i + 1 < n && pattern[i + 1] == '"') {
                    i += 2;
                    continue;
                }
                inQuotes = false;
            }
            ++i;
            continue;
        }
        if (c == '"') {
            inQuotes = true;
        } else if (c == '[') {
            const std::size_t close = pattern.find(']', i);
            i = (close == std::string::npos) ? n : close + 1;
            continue;
        } else if (c == '\\') {
            ++i;
        } else if (c == '%') {
            ++count;
        }
        ++i;
    }
    return count;
}

std::vector<Token> tokenizeNumericSection(const std::string& section)
{
    std::vector<Token> tokens;
    std::string lit;
    const auto flushLit = [&]() {
        if (!lit.empty()) {
            Token t;
            t.kind = Token::Kind::Literal;
            t.text = lit;
            tokens.push_back(t);
            lit.clear();
        }
    };
    std::size_t i = 0;
    const std::size_t n = section.size();
    while (i < n) {
        const char c = section[i];
        if (c == '"') {
            parseQuotedLiteral(section, i, lit);
        } else if (c == '[') {
            int runLen = 0;
            const char elapsed = parseBracketGroup(section, i, runLen);
            if (elapsed != 0) {
                flushLit();
                Token t;
                t.kind = Token::Kind::Elapsed;
                t.letter = elapsed;
                t.count = runLen;
                tokens.push_back(t);
            }
        } else if (c == '\\') {
            if (i + 1 < n) {
                lit += section[i + 1];
                i += 2;
            } else {
                ++i;
            }
        } else if (c == '_') {
            ++i;
            if (i < n) ++i;
            lit += ' ';
        } else if (c == '*') {
            ++i;
            if (i < n) ++i;
        } else if (c == '@') {
            flushLit();
            Token t;
            t.kind = Token::Kind::At;
            tokens.push_back(t);
            ++i;
        } else if ((c == 'E' || c == 'e') && !tokens.empty() &&
                   tokens.back().kind == Token::Kind::Number && !tokens.back().sci) {
            // Scientific suffix E+00 / E-00 / e+00 ...
            std::size_t j = i + 1;
            bool plus = true;
            bool hasSign = false;
            if (j < n && (section[j] == '+' || section[j] == '-')) {
                hasSign = true;
                plus = section[j] == '+';
                ++j;
            }
            std::size_t expDigits = 0;
            while (j < n &&
                   (section[j] == '0' || section[j] == '#' || section[j] == '?')) {
                ++expDigits;
                ++j;
            }
            if (hasSign && expDigits > 0) {
                Token& num = tokens.back();
                num.sci = true;
                num.sciLetter = c;
                num.sciPlus = plus;
                num.sciExpDigits = static_cast<int>(expDigits);
                i = j;
            } else {
                lit += c;
                ++i;
            }
        } else if (c == '0' || c == '#' || c == '?' || c == '.' || c == ',') {
            std::size_t j = i;
            bool hasPlaceholder = false;
            while (j < n && (section[j] == '0' || section[j] == '#' ||
                             section[j] == '?' || section[j] == '.' ||
                             section[j] == ',')) {
                if (section[j] == '0' || section[j] == '#' || section[j] == '?') {
                    hasPlaceholder = true;
                }
                ++j;
            }
            if (hasPlaceholder) {
                flushLit();
                Token t;
                t.kind = Token::Kind::Number;
                t.text = section.substr(i, j - i);
                tokens.push_back(t);
            } else {
                lit += section.substr(i, j - i);
            }
            i = j;
        } else {
            lit += c;
            ++i;
        }
    }
    flushLit();
    return tokens;
}

std::string formatScientific(double scaledValue, const Token& token)
{
    // Decimal places of the mantissa cluster.
    std::size_t decMax = 0;
    const std::size_t dot = token.text.find('.');
    if (dot != std::string::npos) {
        for (std::size_t k = dot + 1; k < token.text.size(); ++k) {
            const char ch = token.text[k];
            if (ch == '0' || ch == '#' || ch == '?') ++decMax;
            else if (ch == '.') break;
        }
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*e", static_cast<int>(decMax), scaledValue);
    const std::string sci = buf; // e.g. "1.23e+04"
    const std::size_t epos = sci.find_first_of("eE");
    double mantissa = scaledValue;
    int exponent = 0;
    if (epos != std::string::npos) {
        mantissa = std::strtod(sci.substr(0, epos).c_str(), nullptr);
        exponent = std::atoi(sci.substr(epos + 1).c_str());
    }
    std::string mantissaCluster = token.text;
    // Grouping does not apply to a mantissa.
    mantissaCluster.erase(
        std::remove(mantissaCluster.begin(), mantissaCluster.end(), ','),
        mantissaCluster.end());
    std::string out = formatNumberCore(std::fabs(mantissa), 1.0, mantissaCluster);
    out += token.sciLetter;
    const int aexp = std::abs(exponent);
    if (exponent < 0) {
        out += '-';
    } else if (token.sciPlus) {
        out += '+';
    }
    out += padLeft(std::to_string(aexp),
                   static_cast<std::size_t>(std::max(token.sciExpDigits, 1)));
    return out;
}

std::string formatNumericSection(const std::string& section, double absValue)
{
    const std::size_t percents = countPercentOutside(section);
    double factor = 1.0;
    for (std::size_t k = 0; k < percents; ++k) {
        factor *= 100.0;
    }
    const std::vector<Token> tokens = tokenizeNumericSection(section);
    std::string out;
    for (const Token& t : tokens) {
        switch (t.kind) {
        case Token::Kind::Literal:
            out += t.text;
            break;
        case Token::Kind::Number:
            if (t.sci) {
                out += formatScientific(absValue * factor, t);
            } else {
                out += formatNumberCore(absValue, factor, t.text);
            }
            break;
        case Token::Kind::At:
            out += formatGeneral(absValue);
            break;
        case Token::Kind::DateCode:
        case Token::Kind::Elapsed:
            break; // unreachable: date sections take the date path
        }
    }
    return out;
}

// ---- civil date conversion (days since 1970-01-01) ----

long long daysFromCivil(long long y, unsigned m, unsigned d)
{
    y -= m <= 2 ? 1 : 0;
    const long long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<long long>(doe) - 719468;
}

struct CivilDate {
    long long year = 0;
    unsigned month = 1;
    unsigned day = 1;
};

CivilDate civilFromDays(long long z)
{
    z += 719468;
    const long long era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long y = static_cast<long long>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2 ? 1 : 0;
    return CivilDate{y, m, d};
}

std::vector<Token> tokenizeDateSection(const std::string& section)
{
    std::vector<Token> tokens;
    std::string lit;
    const auto flushLit = [&]() {
        if (!lit.empty()) {
            Token t;
            t.kind = Token::Kind::Literal;
            t.text = lit;
            tokens.push_back(t);
            lit.clear();
        }
    };
    std::size_t i = 0;
    const std::size_t n = section.size();
    const auto matchAt = [&](const char* word, std::size_t len) {
        if (i + len > n) return false;
        for (std::size_t k = 0; k < len; ++k) {
            if (std::toupper(static_cast<unsigned char>(section[i + k])) != word[k]) {
                return false;
            }
        }
        return true;
    };
    while (i < n) {
        const char c = section[i];
        if (c == '"') {
            parseQuotedLiteral(section, i, lit);
        } else if (c == '[') {
            int runLen = 0;
            const char elapsed = parseBracketGroup(section, i, runLen);
            if (elapsed != 0) {
                flushLit();
                Token t;
                t.kind = Token::Kind::Elapsed;
                t.letter = elapsed;
                t.count = runLen;
                tokens.push_back(t);
            }
        } else if (c == '\\') {
            if (i + 1 < n) {
                lit += section[i + 1];
                i += 2;
            } else {
                ++i;
            }
        } else if (c == '_' ) {
            ++i;
            if (i < n) ++i;
            lit += ' ';
        } else if (c == '*') {
            ++i;
            if (i < n) ++i;
        } else if (c == '@') {
            flushLit();
            Token t;
            t.kind = Token::Kind::At;
            tokens.push_back(t);
            ++i;
        } else if (matchAt("AM/PM", 5) || matchAt("A/P", 3)) {
            flushLit();
            const std::size_t len = matchAt("AM/PM", 5) ? 5 : 3;
            Token t;
            t.kind = Token::Kind::DateCode;
            t.letter = 'A';
            t.count = static_cast<int>(len);
            t.text = section.substr(i, len);
            tokens.push_back(t);
            i += len;
        } else if (c == 'y' || c == 'Y' || c == 'd' || c == 'D' || c == 'h' ||
                   c == 'H' || c == 'm' || c == 'M' || c == 's' || c == 'S') {
            flushLit();
            const char low = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            std::size_t j = i;
            while (j < n &&
                   std::tolower(static_cast<unsigned char>(section[j])) == low) {
                ++j;
            }
            Token t;
            t.kind = Token::Kind::DateCode;
            t.letter = low;
            t.count = static_cast<int>(j - i);
            tokens.push_back(t);
            i = j;
        } else {
            lit += c;
            ++i;
        }
    }
    flushLit();
    return tokens;
}

std::string formatDateSection(const std::string& section, double serial, bool date1904)
{
    const std::vector<Token> tokens = tokenizeDateSection(section);

    // Classify m tokens: minutes when following an h (or elapsed h)
    // code token, or preceding an s (or elapsed s) code token.
    std::vector<bool> isMinute(tokens.size(), false);
    bool hasSeconds = false;
    bool hasMinutes = false;
    bool hasHours = false;
    bool hasAmPm = false;
    for (std::size_t idx = 0; idx < tokens.size(); ++idx) {
        const Token& t = tokens[idx];
        if (t.kind == Token::Kind::Elapsed) {
            if (t.letter == 's') hasSeconds = true;
            if (t.letter == 'h') hasHours = true;
            continue;
        }
        if (t.kind != Token::Kind::DateCode) continue;
        if (t.letter == 's') hasSeconds = true;
        if (t.letter == 'h') hasHours = true;
        if (t.letter == 'A') hasAmPm = true;
        if (t.letter != 'm') continue;
        // Previous code token.
        for (long long p = static_cast<long long>(idx) - 1; p >= 0; --p) {
            const Token& pt = tokens[static_cast<std::size_t>(p)];
            if (pt.kind == Token::Kind::Literal) continue;
            if (pt.letter == 'h') isMinute[idx] = true;
            break;
        }
        // Next code token.
        for (std::size_t q = idx + 1; q < tokens.size(); ++q) {
            const Token& nt = tokens[q];
            if (nt.kind == Token::Kind::Literal) continue;
            if (nt.letter == 's') isMinute[idx] = true;
            break;
        }
        if (isMinute[idx]) hasMinutes = true;
    }
    bool hasElapsed = false;
    for (const Token& t : tokens) {
        if (t.kind == Token::Kind::Elapsed) hasElapsed = true;
    }

    long long daySerial = static_cast<long long>(std::floor(serial));
    const double frac = serial - static_cast<double>(daySerial);
    const long double fracSecs = static_cast<long double>(frac) * 86400.0L;
    long long totalSecs = 0;
    if (hasSeconds || hasElapsed) {
        totalSecs = static_cast<long long>(
            std::floor(fracSecs + 0.5L + fracSecs * 1e-12L));
    } else if (hasMinutes) {
        totalSecs = static_cast<long long>(
            std::floor(fracSecs / 60.0L + 0.5L)) * 60;
    } else if (hasHours) {
        totalSecs = static_cast<long long>(
            std::floor(fracSecs / 3600.0L + 0.5L)) * 3600;
    } else {
        totalSecs = static_cast<long long>(fracSecs);
    }
    if (totalSecs >= 86400) {
        totalSecs -= 86400;
        ++daySerial;
    }
    const int hour24 = static_cast<int>(totalSecs / 3600);
    const int minute = static_cast<int>((totalSecs % 3600) / 60);
    const int second = static_cast<int>(totalSecs % 60);

    const long long epochUnix = date1904 ? daysFromCivil(1904, 1, 1)
                                         : daysFromCivil(1899, 12, 30);
    const long long unixDays = epochUnix + daySerial;
    const CivilDate civil = civilFromDays(unixDays);
    const long long weekday = ((unixDays + 4) % 7 + 7) % 7; // 0 = Sunday

    static const char* const kMonthShort[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    static const char* const kMonthLong[] = {
        "January", "February", "March", "April", "May", "June",
        "July", "August", "September", "October", "November", "December"};
    static const char* const kWeekdayShort[] = {
        "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char* const kWeekdayLong[] = {
        "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};

    const long double totalSerialSecs = static_cast<long double>(serial) * 86400.0L;

    std::string out;
    for (std::size_t idx = 0; idx < tokens.size(); ++idx) {
        const Token& t = tokens[idx];
        switch (t.kind) {
        case Token::Kind::Literal:
            out += t.text;
            break;
        case Token::Kind::At:
            out += formatGeneral(serial);
            break;
        case Token::Kind::Elapsed: {
            long long total = 0;
            if (t.letter == 'h') {
                total = static_cast<long long>(std::floor(totalSerialSecs / 3600.0L));
            } else if (t.letter == 'm') {
                total = static_cast<long long>(std::floor(totalSerialSecs / 60.0L));
            } else {
                total = static_cast<long long>(std::floor(totalSerialSecs));
            }
            std::string num = std::to_string(total);
            if (t.count >= 2) {
                num = padLeft(num, static_cast<std::size_t>(t.count));
            }
            out += num;
            break;
        }
        case Token::Kind::DateCode:
            if (t.letter == 'y') {
                if (t.count >= 3) {
                    out += padLeft(std::to_string(civil.year), 4);
                } else {
                    long long yy = civil.year % 100;
                    if (yy < 0) yy += 100;
                    out += padLeft(std::to_string(yy), 2);
                }
            } else if (t.letter == 'd') {
                if (t.count == 1) {
                    out += std::to_string(civil.day);
                } else if (t.count == 2) {
                    out += padLeft(std::to_string(civil.day), 2);
                } else if (t.count == 3) {
                    out += kWeekdayShort[weekday];
                } else {
                    out += kWeekdayLong[weekday];
                }
            } else if (t.letter == 'h') {
                int hour = hour24;
                if (hasAmPm) {
                    hour %= 12;
                    if (hour == 0) hour = 12;
                }
                out += (t.count >= 2) ? padLeft(std::to_string(hour), 2)
                                      : std::to_string(hour);
            } else if (t.letter == 'm') {
                if (isMinute[idx]) {
                    out += (t.count >= 2) ? padLeft(std::to_string(minute), 2)
                                          : std::to_string(minute);
                } else if (t.count == 1) {
                    out += std::to_string(civil.month);
                } else if (t.count == 2) {
                    out += padLeft(std::to_string(civil.month), 2);
                } else if (t.count == 3) {
                    out += kMonthShort[civil.month - 1];
                } else if (t.count == 4) {
                    out += kMonthLong[civil.month - 1];
                } else {
                    out += kMonthShort[civil.month - 1][0];
                }
            } else if (t.letter == 's') {
                out += (t.count >= 2) ? padLeft(std::to_string(second), 2)
                                      : std::to_string(second);
            } else if (t.letter == 'A') {
                const bool pm = hour24 >= 12;
                const std::string up = upperCopy(t.text);
                if (up.find("AM/PM") != std::string::npos) {
                    out += (t.text == lowerCopy(t.text))
                               ? (pm ? "pm" : "am")
                               : (pm ? "PM" : "AM");
                } else {
                    out += (t.text == lowerCopy(t.text))
                               ? (pm ? "p" : "a")
                               : (pm ? "P" : "A");
                }
            }
            break;
        case Token::Kind::Number:
            break; // digits in a date section are literals (tokenizer)
        }
    }
    return out;
}

} // namespace

bool isDateFormatId(int numFmtId, const std::map<int, std::string>& customFormats)
{
    const std::string pattern = resolvePattern(numFmtId, customFormats);
    const std::string trimmed = trimCopy(pattern);
    if (lowerCopy(trimmed) == "general" || trimmed == "@") {
        return false;
    }
    for (const std::string& section : splitSections(pattern)) {
        if (isDateSection(section)) {
            return true;
        }
    }
    return false;
}

std::string formatExcelNumber(double value, int numFmtId,
                              const std::map<int, std::string>& customFormats,
                              bool date1904)
{
    if (!std::isfinite(value)) {
        return formatGeneral(value);
    }
    const std::string pattern = resolvePattern(numFmtId, customFormats);
    const std::string trimmed = trimCopy(pattern);
    if (lowerCopy(trimmed) == "general") {
        return formatGeneral(value);
    }
    if (trimmed == "@") {
        return formatGeneral(value);
    }

    const std::vector<std::string> sections = splitSections(pattern);
    if (sections.empty() || (sections.size() == 1 && trimCopy(sections[0]).empty())) {
        return formatGeneral(value);
    }

    std::size_t idx = 0;
    const bool negative = value < 0;
    if (negative) {
        idx = sections.size() >= 2 ? 1 : 0;
    } else if (value == 0.0) {
        idx = sections.size() >= 3 ? 2 : 0;
    }
    const std::string& section = sections[idx];
    if (trimCopy(section).empty()) {
        return ""; // an empty section hides the value (Excel semantics)
    }
    if (lowerCopy(trimCopy(section)) == "general") {
        if (negative && sections.size() == 1) {
            return formatGeneral(value);
        }
        return formatGeneral(std::fabs(value));
    }
    if (trimCopy(section) == "@") {
        if (negative && sections.size() == 1) {
            return formatGeneral(value);
        }
        return formatGeneral(std::fabs(value));
    }

    const double absValue = std::fabs(value);
    std::string formatted;
    if (isDateSection(section)) {
        if (negative) {
            return "##########";
        }
        formatted = formatDateSection(section, absValue, date1904);
    } else {
        formatted = formatNumericSection(section, absValue);
    }

    if (negative && sections.size() == 1 && !formatted.empty() &&
        formatted[0] != '-') {
        formatted = "-" + formatted;
    }
    return formatted;
}

} // namespace fc
