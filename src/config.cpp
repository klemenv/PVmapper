#include "config.hpp"

#include <fstream>

static constexpr int pvmapper_default_listen_port = 5053;
static constexpr int ca_default_search_port = 5064;

static std::string strip(const std::string& str)
{
    size_t first = str.find_first_not_of(" \t\n\r\f\v");
    if (std::string::npos == first) {
        return str; // String is all whitespace
    }
    size_t last = str.find_last_not_of(" \t\n\r\f\v");
    return str.substr(first, (last - first + 1));
}

static std::vector<unsigned> parseListUnsigned(const std::string& str, char delimiter=',')
{
    std::vector<unsigned> tokens;
    size_t start = 0;
    size_t end = str.find(delimiter);

    while (end != std::string::npos) {
        auto tmp = strip(str.substr(start, end - start));
        auto num = (unsigned)atol(tmp.c_str());
        if (num == 0 && tmp != "0") {
            return {};
        }
        tokens.push_back(num);
        start = end + 1;
        end = str.find(delimiter, start);
    }
    auto tmp = strip(str.substr(start, end - start));
    auto num = (unsigned)atol(tmp.c_str());
    if (num == 0 && tmp != "0") {
        return {};
    }
    tokens.push_back(num); // Add the last token
    return tokens;
}

void Config::parseFile(const std::string& path)
{
    std::regex reAllowPvs    ("^[ \t]*ALLOW_PV[= \t]+([^# ]*)[ \t]*(#.*)?$");
    std::regex reDenyPvs     ("^[ \t]*DENY_PV[= \t]+([^# ]*)[ \t]*(#.*)?$");
    std::regex reAllowClients("^[ \t]*ALLOW_CLIENT[= \t]+([^# ]*)[ \t]*(#.*)?$");
    std::regex reDenyClients ("^[ \t]*DENY_CLIENT[= \t]+([^# ]*)[ \t]*(#.*)?$");
    std::regex reLogLevel    ("^[ \t]*LOG_LEVEL[= \t]([^# \t]*)[ \t]*(#.*)?$");
    std::regex reLogFacility ("^[ \t]*SYSLOG_FACILITY[= \t]([^# \t]*)[ \t]*(#.*)?$");
    std::regex reLogId       ("^[ \t]*SYSLOG_ID[= \t]([^# \t]*)[ \t]*(#.*)?$");
    std::regex reEnableDns   ("^[ \t]*ENABLE_DNS[= \t]+([^# \t]*)[ \t]*(#.*)?$");
    std::regex reSearchInt   ("^[ \t]*SEARCH_INTERVALS[= \t]+([0-9, ]+)[ \t]*(#.*)?$");
    std::regex rePurgeDelay  ("^[ \t]*PURGE_DELAY[= \t]+([0-9]+)[ \t]*(#.*)?$");
    std::regex reCaListenAddr("^[ \t]*CA_LISTEN_ADDRESS[= \t]+([0-9]{1,3}(\\.[0-9]{1,3}){3}):([0-9]{1,5})");
    std::regex reCaSearchAddr("^[ \t]*CA_SEARCH_ADDRESS[= \t]+([0-9]{1,3}(\\.[0-9]{1,3}){3})(:([0-9]{1,5}))?");

    auto toLower = [](const std::string& s) {
        std::string o;
        for (auto c: s) {
            o += static_cast<char>(std::tolower(c));
        }
        return o;
    };

    std::ifstream file(path);
    std::string line;
    while (std::getline(file, line)) {
        std::smatch tokens;

        // Strip off any comments
        auto pos = line.find_first_of('#');
        if (pos != std::string::npos) {
            line = line.erase(pos);
        }
        pos = line.find_last_not_of(' ');
        if (pos != std::string::npos) {
            line = line.erase(pos + 1);
        }

        if (std::regex_match(line, tokens, reAllowPvs)) {
            auto pattern = tokens[1].str();
            AccessControl::Entry entry = {AccessControl::ALLOW, std::regex(pattern), line};
            access_control.pvs.emplace_back(entry);
        } else if (std::regex_match(line, tokens, reDenyPvs)) {
            auto pattern = tokens[1].str();
            AccessControl::Entry entry = {AccessControl::DENY, std::regex(pattern), line};
            access_control.pvs.emplace_back(entry);
        } else if (std::regex_match(line, tokens, reAllowClients)) {
            auto pattern = tokens[1].str();
            AccessControl::Entry entry = {AccessControl::ALLOW, std::regex(pattern), line};
            access_control.clients.emplace_back(entry);
        } else if (std::regex_match(line, tokens, reDenyClients)) {
            auto pattern = tokens[1].str();
            AccessControl::Entry entry = {AccessControl::DENY, std::regex(pattern), line};
            access_control.clients.emplace_back(entry);

        } else if (std::regex_match(line, tokens, reLogLevel)) {
            if      (toLower(tokens[1].str()) == "info")    { log_level = Log::Level::Info; }
            else if (toLower(tokens[1].str()) == "verbose") { log_level = Log::Level::Verbose; }
            else if (toLower(tokens[1].str()) == "debug")   { log_level = Log::Level::Debug; }
            else if (toLower(tokens[1].str()) == "error")   { log_level = Log::Level::Error; }
            else { fprintf(stderr, "ERROR: Invalid config value LOG_LEVEL=%s\n", tokens[1].str().c_str()); }

        } else if (std::regex_match(line, tokens, reLogFacility)) {
            syslog_facility = tokens[1].str();

        } else if (std::regex_match(line, tokens, reLogId)) {
            syslog_id = tokens[1].str();

        } else if (std::regex_match(line, tokens, reEnableDns)) {
            auto val = toLower(tokens[1].str());
            if      (val == "true" || val == "1" || val == "yes") { enable_dns = true; }
            else if (val == "false" || val == "0" || val == "no") { enable_dns = false; }
            else { fprintf(stderr, "ERROR: Invalid config value ENABLE_DNS=%s\n", tokens[1].str().c_str()); }

        } else if (std::regex_match(line, tokens, reSearchInt)) {
            search_intervals = parseListUnsigned(tokens[1].str());
            if (search_intervals.empty()) {
                fprintf(stderr, "ERROR: Invalid config value SEARCH_INTERVALS=%s\n", tokens[1].str().c_str());
                search_intervals = {1, 5, 10, 30, 60, 300};
            }
        } else if (std::regex_match(line, tokens, rePurgeDelay)) {
            auto tmp = std::atol(tokens[1].str().c_str());
            if (tmp > 0) { purge_delay = static_cast<unsigned>(tmp); }
            else { fprintf(stderr, "ERROR: Invalid config value PURGE_DELAY=%s\n", tokens[1].str().c_str()); }

        } else if (std::regex_match(line, tokens, reCaListenAddr)) {
            auto addr = tokens[1].str();
            auto port = std::atol(tokens[3].str().c_str());
            if (port > 0 && port < 65535) {
                ca_listen_addresses.emplace_back(addr, port);
            }

        } else if (std::regex_match(line, tokens, reCaSearchAddr)) {
            auto addr = tokens[1].str();
            auto port = ca_default_search_port;
            if (tokens[4].matched) {
                port = std::atol(tokens[4].str().c_str());
            }
            if (port > 0 && port < 65535) {
                ca_search_addresses.emplace_back(addr, port);
            }

        }
    }

    if (ca_listen_addresses.empty()) {
        ca_listen_addresses.emplace_back("0.0.0.0", pvmapper_default_listen_port);
    }
}
