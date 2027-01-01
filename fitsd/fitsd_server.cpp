/**
 * @file    fitsd_server.cpp
 * @brief   Fitsd::Server, which gathers telemetry and writes the telemkeys file
 * @author  David Hale <dhale@astro.caltech.edu>
 *
 * Each telemetry keyword has a max_age. Every cycle the latest sample of each
 * InfluxDB keyword is queried, one query per bucket, and MQTT keywords are
 * updated as messages arrive. The telemkeys file is then rewritten with only
 * the keywords whose latest sample is no older than its max_age, plus TELEMUT,
 * the time the file was written. A keyword that is missing or too old is
 * omitted rather than written with an old value.
 *
 * The file is written to a temporary file in the same directory and renamed
 * into place, so a reader always sees a complete file.
 *
 */

#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <map>
#include <regex>
#include <sstream>
#include <thread>

#include <nlohmann/json.hpp>

#include "fitsd.h"
#include "sd_notify.h"

namespace Fitsd {

    /***** Fitsd::now *********************************************************/
    /**
     * @brief      current time
     * @return     unix time in sec, including the fraction
     *
     */
    static double now() {
        struct timespec ts{};
        clock_gettime(CLOCK_REALTIME, &ts);
        return ts.tv_sec + ts.tv_nsec / 1e9;
    }
    /***** Fitsd::now *********************************************************/


    /***** Fitsd::parse_number ************************************************/
    /**
     * @brief      convert a whole string to a finite double
     * @param[in]  str     string to convert
     * @param[out] number  converted value
     * @return     true if the entire string is a finite number
     *
     */
    static bool parse_number(const std::string &str, double &number) {
        try {
            size_t pos;
            number = std::stod(str, &pos);
            return (pos == str.size() && std::isfinite(number));
        }
        catch (const std::exception &) {
            return false;
        }
    }
    /***** Fitsd::parse_number ************************************************/


    /***** Fitsd::split_fields ************************************************/
    /**
     * @brief      split a string at whitespace, keeping double-quoted text together
     * @param[in]  str     string to split
     * @param[out] fields  the fields, with the quote characters removed
     * @return     false if the quotes are unbalanced
     *
     * Quotes may enclose a whole field or part of one, so " BACKPLANE_TEMP"
     * gives a field with a leading space, Channel="AC/DC 24V" gives the field
     * Channel=AC/DC 24V, and "" gives an empty field.
     *
     */
    static bool split_fields(const std::string &str, std::vector<std::string> &fields) {
        std::string field;
        bool in_quotes = false;
        bool in_field = false;

        fields.clear();
        for (char c : str) {
            if (c == '"') {
                in_quotes = !in_quotes;
                in_field = true;
            }
            else if (!in_quotes && std::isspace(static_cast<unsigned char>(c))) {
                if (in_field) { fields.push_back(field); field.clear(); in_field = false; }
            }
            else {
                field += c;
                in_field = true;
            }
        }
        if (in_field) fields.push_back(field);
        return !in_quotes;
    }
    /***** Fitsd::split_fields ************************************************/


    /***** Fitsd::split_csv ***************************************************/
    /**
     * @brief      split one line of CSV into fields
     * @param[in]  line  one line, without the line ending
     * @return     the fields, with any quoting removed
     *
     */
    static std::vector<std::string> split_csv(const std::string &line) {
        std::vector<std::string> fields;
        std::string field;
        bool in_quotes = false;

        for (size_t i = 0; i < line.size(); ++i) {
            char c = line[i];
            if (in_quotes) {
                if (c != '"') field += c;
                else if (i + 1 < line.size() && line[i + 1] == '"') { field += '"'; ++i; }  // "" is a literal quote
                else in_quotes = false;
            }
            else if (c == '"') in_quotes = true;
            else if (c == ',') { fields.push_back(field); field.clear(); }
            else field += c;
        }
        fields.push_back(field);
        return fields;
    }
    /***** Fitsd::split_csv ***************************************************/


    /***** Fitsd::unix_from_rfc3339 *******************************************/
    /**
     * @brief      convert an InfluxDB time "YYYY-MM-DDThh:mm:ss.nnnnnnnnnZ" to unix time
     * @param[in]  str  time string, always UTC from InfluxDB
     * @return     unix time in sec, or 0 if the string can't be parsed
     *
     */
    static double unix_from_rfc3339(const std::string &str) {
        struct tm tm{};
        int n = 0;

        if (std::sscanf(str.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d%n", &tm.tm_year, &tm.tm_mon, &tm.tm_mday,
                        &tm.tm_hour, &tm.tm_min, &tm.tm_sec, &n) != 6) return 0;
        tm.tm_year -= 1900;
        tm.tm_mon  -= 1;

        double t = static_cast<double>(timegm(&tm));

        // add the fraction of a second, if there is one
        //
        if (static_cast<size_t>(n) < str.size() && str[n] == '.') {
            double place = 0.1;
            for (size_t i = n + 1; i < str.size() && std::isdigit(static_cast<unsigned char>(str[i])); ++i, place /= 10) {
                t += (str[i] - '0') * place;
            }
        }
        return t;
    }
    /***** Fitsd::unix_from_rfc3339 *******************************************/


    /***** Fitsd::isot_from_unix **********************************************/
    /**
     * @brief      convert unix time to "YYYY-MM-DDThh:mm:ss.sss" UTC
     * @param[in]  t  unix time in sec
     * @return     formatted time
     *
     */
    static std::string isot_from_unix(double t) {
        time_t sec = static_cast<time_t>(std::floor(t));
        long msec = std::lround((t - sec) * 1000);
        if (msec == 1000) { ++sec; msec = 0; }

        struct tm tm{};
        gmtime_r(&sec, &tm);

        char buf[80];
        std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03ld",
                      tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, msec);
        return std::string(buf);
    }
    /***** Fitsd::isot_from_unix **********************************************/


    /***** Fitsd::format_value ************************************************/
    /**
     * @brief      format a keyword's latest sample for the telemkeys file
     * @param[in]  key     the keyword
     * @param[out] out     formatted value
     * @param[out] reason  why the value can't be used, if it can't
     * @return     true if the value can be used
     *
     * A %s format writes the sample as text. Any other format, including
     * "isot", requires a number, which is first multiplied by scale.
     *
     */
    static bool format_value(const Keyword &key, std::string &out, std::string &reason) {
        char buf[80];

        if (key.format.back() == 's') {
            std::snprintf(buf, sizeof(buf), key.format.c_str(), key.value.c_str());
            out = buf;
        }
        else {
            double number;
            if (!parse_number(key.value, number)) {
                reason = "value \"" + key.value + "\" is not a number";
                return false;
            }
            number *= key.scale;
            if (key.format == "isot") out = isot_from_unix(number);
            else {
                std::snprintf(buf, sizeof(buf), key.format.c_str(), number);
                out = buf;
            }
        }

        // camerad would reject the line
        //
        if (out.find('=') != std::string::npos || out.find("//") != std::string::npos) {
            reason = "value \"" + out + "\" contains = or //";
            return false;
        }
        return true;
    }
    /***** Fitsd::format_value ************************************************/


    /***** Fitsd::lookup ******************************************************/
    /**
     * @brief      find an item in a JSON payload
     * @param[in]  json  the payload
     * @param[in]  key   a top-level key, or a JSON pointer if it begins with "/"
     * @return     reference to the item
     * @throws     nlohmann::json::exception if it isn't there
     *
     */
    static const nlohmann::json &lookup(const nlohmann::json &json, const std::string &key) {
        if (key[0] == '/') return json.at(nlohmann::json::json_pointer(key));
        return json.at(key);
    }
    /***** Fitsd::lookup ******************************************************/


    /***** Fitsd::write_response **********************************************/
    /**
     * @brief      libcurl write callback, appends the response to a string
     *
     */
    static size_t write_response(char* data, size_t size, size_t nmemb, void* userdata) {
        static_cast<std::string*>(userdata)->append(data, size * nmemb);
        return size * nmemb;
    }
    /***** Fitsd::write_response **********************************************/


    /***** Fitsd::Server::Server **********************************************/
    /**
     * @brief      class constructor
     *
     */
    Server::Server() : is_running(true), mqtt_port(1883), cycle(1), is_new_message(false),
                       curl(nullptr), mosq(nullptr), is_mqtt_started(false), is_mqtt_connected(false) {
    }
    /***** Fitsd::Server::Server **********************************************/


    /***** Fitsd::Server::~Server *********************************************/
    /**
     * @brief      class deconstructor
     *
     */
    Server::~Server() {
        if (this->curl != nullptr) curl_easy_cleanup(this->curl);
    }
    /***** Fitsd::Server::~Server *********************************************/


    /***** Fitsd::Server::configure *******************************************/
    /**
     * @brief      apply the configuration file
     * @return     ERROR or NO_ERROR
     *
     * Every problem found is logged before returning, so that one run
     * reports all of them.
     *
     */
    long Server::configure() {
        std::string function = "Fitsd::Server::configure";
        std::stringstream message;
        long error = NO_ERROR;

        for (int entry = 0; entry < this->config.n_rows; entry++) {
            const std::string &param = this->config.param[entry];
            const std::string &arg   = this->config.arg[entry];

            if (param == "INFLUXKEY" || param == "MQTTKEY") {
                if (this->add_keyword(param, arg) != NO_ERROR) error = ERROR;
                continue;
            }

            if (param == "INFLUX_URL") {
                this->influx_url = arg;
                while (!this->influx_url.empty() && this->influx_url.back() == '/') this->influx_url.pop_back();
            }
            else if (param == "INFLUX_ORG") this->influx_org = arg;
            else if (param == "MQTT_HOST")  this->mqtt_host = arg;
            else if (param == "TELEMKEYS")  this->telemkeys_file = arg;
            else if (param == "MQTT_PORT") {
                double port;
                if (!parse_number(arg, port) || port < 1 || port > 65535 || port != std::floor(port)) {
                    logwrite(function, "ERROR bad MQTT_PORT=" + arg + ": expected 1 to 65535");
                    error = ERROR;
                    continue;
                }
                this->mqtt_port = static_cast<int>(port);
            }
            else if (param == "CYCLE") {
                if (!parse_number(arg, this->cycle) || this->cycle <= 0) {
                    logwrite(function, "ERROR bad CYCLE=" + arg + ": expected seconds > 0");
                    error = ERROR;
                    continue;
                }
            }
            else continue;

            message.str(""); message << "config:" << param << "=" << arg;
            logwrite(function, message.str());
        }

        // count the keywords from each source
        //
        size_t n_influx = 0, n_mqtt = 0;
        for (const auto &key : this->keywords) {
            if (key.source == Keyword::Source::INFLUX) n_influx++; else n_mqtt++;
        }

        if (this->telemkeys_file.empty()) {
            logwrite(function, "ERROR TELEMKEYS not specified in configuration file");
            error = ERROR;
        }

        if (n_influx > 0) {
            if (this->influx_url.empty() || this->influx_org.empty()) {
                logwrite(function, "ERROR INFLUXKEY requires INFLUX_URL and INFLUX_ORG");
                error = ERROR;
            }
            const char* token = std::getenv("FITSD_INFLUX_TOKEN");
            if (token == nullptr || *token == '\0') {
                logwrite(function, "ERROR INFLUXKEY requires the environment variable FITSD_INFLUX_TOKEN");
                error = ERROR;
            }
            else this->influx_token = token;
        }

        if (n_mqtt > 0 && this->mqtt_host.empty()) {
            logwrite(function, "ERROR MQTTKEY requires MQTT_HOST");
            error = ERROR;
        }

        if (error != NO_ERROR) return error;

        if (n_influx > 0 && (this->curl = curl_easy_init()) == nullptr) {
            logwrite(function, "ERROR initializing libcurl");
            return ERROR;
        }

        this->build_queries();

        message.str(""); message << n_influx << " InfluxDB keywords from " << this->buckets.size() << " buckets, "
                                 << n_mqtt << " MQTT keywords from " << this->topics.size() << " topics";
        logwrite(function, message.str());

        if (n_influx + n_mqtt == 0) logwrite(function, "NOTICE: no keywords configured, only TELEMUT will be written");

        return NO_ERROR;
    }
    /***** Fitsd::Server::configure *******************************************/


    /***** Fitsd::Server::add_keyword *****************************************/
    /**
     * @brief      validate one keyword entry from the configuration file and add it
     * @param[in]  param  INFLUXKEY or MQTTKEY
     * @param[in]  arg    the fields between the parentheses
     * @return     ERROR or NO_ERROR
     *
     * INFLUXKEY=( keyword max_age scale format bucket measurement field tagkey=tagvalue|- "comment" )
     * MQTTKEY=( keyword max_age scale format topic jsonkey timestampkey|- s|ms|- "comment" )
     *
     */
    long Server::add_keyword(const std::string &param, const std::string &arg) {
        std::string function = "Fitsd::Server::add_keyword";
        std::vector<std::string> fields;
        Keyword key;

        auto bad = [&](const std::string &why) {
            logwrite(function, "ERROR " + param + "=( " + arg + " ): " + why);
            return ERROR;
        };

        if (!split_fields(arg, fields)) return bad("unbalanced quotes");
        if (fields.size() != 9) return bad("expected 9 fields but found " + std::to_string(fields.size()));

        key.source  = (param == "INFLUXKEY" ? Keyword::Source::INFLUX : Keyword::Source::MQTT);
        key.keyword = fields[0];
        key.format  = fields[3];
        key.comment = fields[8];

        if (!std::regex_match(key.keyword, std::regex("[A-Z0-9_-]{1,8}"))) {
            return bad("keyword must be 1 to 8 of A-Z, 0-9, _ or -");
        }
        if (key.keyword == "TELEMUT") return bad("TELEMUT is written by fitsd itself");
        for (const auto &other : this->keywords) {
            if (other.keyword == key.keyword) return bad("duplicate keyword " + key.keyword);
        }
        if (!parse_number(fields[1], key.max_age) || key.max_age <= 0) return bad("max_age must be seconds > 0");
        if (!parse_number(fields[2], key.scale)) return bad("scale must be a number");
        if (key.format != "isot" && !std::regex_match(key.format, std::regex("%[-+ #0]*[0-9]*(\\.[0-9]+)?[eEfgGs]"))) {
            return bad("format must be isot or one printf conversion of e, E, f, g, G or s");
        }
        if (key.comment.find("//") != std::string::npos) return bad("comment must not contain //");

        if (key.source == Keyword::Source::INFLUX) {
            key.bucket      = fields[4];
            key.measurement = fields[5];
            key.field       = fields[6];
            if (fields[7] != "-") {
                size_t pos = fields[7].find('=');
                if (pos == std::string::npos || pos == 0) return bad("expected tagkey=tagvalue or -");
                key.tagkey   = fields[7].substr(0, pos);
                key.tagvalue = fields[7].substr(pos + 1);
            }
            for (const auto &str : { key.bucket, key.measurement, key.field, key.tagkey, key.tagvalue }) {
                if (str.find('\\') != std::string::npos) return bad("backslash not allowed");
            }
        }
        else {
            key.topic   = fields[4];
            key.jsonkey = fields[5];
            if (key.topic.find('+') != std::string::npos) return bad("topic must not be a wildcard");
            if (fields[6] != "-") key.tskey = fields[6];
            if (fields[7] == "s")       key.tsscale = 1;
            else if (fields[7] == "ms") key.tsscale = 0.001;
            else if (fields[7] != "-" || !key.tskey.empty()) return bad("timestamp units must be s or ms, or - when there is no timestamp key");
            for (const auto &str : { key.jsonkey, key.tskey }) {
                if (str.empty() || str[0] != '/') continue;
                try { nlohmann::json::json_pointer pointer(str); }
                catch (const nlohmann::json::exception &e) { return bad("bad JSON pointer " + str); }
            }
        }

        this->keywords.push_back(key);
        return NO_ERROR;
    }
    /***** Fitsd::Server::add_keyword *****************************************/


    /***** Fitsd::Server::build_queries ***************************************/
    /**
     * @brief      group the InfluxDB keywords by bucket and build one query for each
     *
     * The query asks for the last sample of each keyword's series within the
     * largest max_age of the bucket's keywords, so a series with nothing that
     * recent returns nothing.
     *
     */
    void Server::build_queries() {
        this->buckets.clear();
        this->topics.clear();

        for (size_t i = 0; i < this->keywords.size(); i++) {
            const Keyword &key = this->keywords[i];

            if (key.source == Keyword::Source::MQTT) {
                if (std::find(this->topics.begin(), this->topics.end(), key.topic) == this->topics.end()) {
                    this->topics.push_back(key.topic);
                }
                continue;
            }

            auto bucket = std::find_if(this->buckets.begin(), this->buckets.end(),
                                       [&key](const Bucket &b) { return b.name == key.bucket; });
            if (bucket == this->buckets.end()) {
                this->buckets.emplace_back();
                bucket = this->buckets.end() - 1;
                bucket->name = key.bucket;
            }
            bucket->keys.push_back(i);
        }

        for (auto &bucket : this->buckets) {
            std::stringstream filter;
            double max_age = 0;

            for (size_t n = 0; n < bucket.keys.size(); n++) {
                const Keyword &key = this->keywords[bucket.keys[n]];
                max_age = std::max(max_age, key.max_age);
                filter << (n > 0 ? " or " : "")
                       << "(r._measurement == \"" << key.measurement << "\" and r._field == \"" << key.field << "\"";
                if (!key.tagkey.empty()) filter << " and r[\"" << key.tagkey << "\"] == \"" << key.tagvalue << "\"";
                filter << ")";
            }

            std::stringstream flux;
            flux << "from(bucket: \"" << bucket.name << "\")"
                 << " |> range(start: -" << static_cast<long>(std::ceil(max_age)) << "s)"
                 << " |> filter(fn: (r) => " << filter.str() << ")"
                 << " |> last()";
            bucket.flux = flux.str();
        }
    }
    /***** Fitsd::Server::build_queries ***************************************/


    /***** Fitsd::Server::query_influx ****************************************/
    /**
     * @brief      query every bucket for the latest samples
     *
     */
    void Server::query_influx() {
        for (auto &bucket : this->buckets) this->query_bucket(bucket);
    }
    /***** Fitsd::Server::query_influx ****************************************/


    /***** Fitsd::Server::query_bucket ****************************************/
    /**
     * @brief      query one bucket and store the latest sample of each of its keywords
     * @param[in]  bucket  the bucket to query
     *
     * The CSV response has a header row followed by data rows for each table,
     * a blank line between tables, and CRLF line endings. A keyword with no
     * row keeps its previous sample, which then ages out.
     *
     * Errors are logged only when they change.
     *
     */
    void Server::query_bucket(Bucket &bucket) {
        std::string function = "Fitsd::Server::query_bucket";
        std::string response;
        std::string error;

        char* org = curl_easy_escape(this->curl, this->influx_org.c_str(), 0);
        std::string url = this->influx_url + "/api/v2/query?org=" + std::string(org ? org : "");
        curl_free(org);

        struct curl_slist* headers = nullptr;
        headers = curl_slist_append(headers, ("Authorization: Token " + this->influx_token).c_str());
        headers = curl_slist_append(headers, "Accept: application/csv");
        headers = curl_slist_append(headers, "Content-type: application/vnd.flux");

        curl_easy_setopt(this->curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(this->curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(this->curl, CURLOPT_POSTFIELDS, bucket.flux.c_str());
        curl_easy_setopt(this->curl, CURLOPT_WRITEFUNCTION, write_response);
        curl_easy_setopt(this->curl, CURLOPT_WRITEDATA, &response);
        curl_easy_setopt(this->curl, CURLOPT_TIMEOUT_MS, QUERY_TIMEOUT_MS);
        curl_easy_setopt(this->curl, CURLOPT_NOSIGNAL, 1L);

        CURLcode res = curl_easy_perform(this->curl);

        curl_easy_setopt(this->curl, CURLOPT_HTTPHEADER, nullptr);
        curl_slist_free_all(headers);

        long http_code = 0;
        if (res != CURLE_OK) error = curl_easy_strerror(res);
        else {
            curl_easy_getinfo(this->curl, CURLINFO_RESPONSE_CODE, &http_code);
            if (http_code != 200) {
                error = "HTTP " + std::to_string(http_code) + " " + response.substr(0, response.find_first_of("\r\n"));
            }
        }

        if (error.empty()) {
            std::istringstream lines(response);
            std::string line;
            std::vector<std::string> header;
            const std::lock_guard<std::mutex> lock(this->keywords_mutex);

            while (std::getline(lines, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) { header.clear(); continue; }  // a new table follows

                std::vector<std::string> row = split_csv(line);
                if (header.empty()) { header = row; continue; }

                std::map<std::string, std::string> column;
                for (size_t i = 0; i < header.size() && i < row.size(); i++) column[header[i]] = row[i];

                if (column.count("error") > 0) { error = column["error"]; break; }

                for (size_t k : bucket.keys) {
                    Keyword &key = this->keywords[k];
                    if (column["_measurement"] != key.measurement || column["_field"] != key.field) continue;
                    if (!key.tagkey.empty() && column[key.tagkey] != key.tagvalue) continue;
                    double sampletime = unix_from_rfc3339(column["_time"]);
                    if (sampletime >= key.sampletime) {
                        key.value = column["_value"];
                        key.sampletime = sampletime;
                    }
                }
            }
        }

        if (error != bucket.lasterror) {
            if (error.empty()) logwrite(function, "query of bucket " + bucket.name + " recovered");
            else logwrite(function, "ERROR querying bucket " + bucket.name + ": " + error);
            bucket.lasterror = error;
        }
    }
    /***** Fitsd::Server::query_bucket ****************************************/


    /***** Fitsd::Server::render **********************************************/
    /**
     * @brief      write the telemkeys file
     *
     * Writes one KEYWORD=VALUE//COMMENT line for each keyword whose latest
     * sample is no older than its max_age, in configuration file order, then
     * TELEMUT. A keyword that is omitted, or written again after being omitted,
     * is logged once at the change.
     *
     */
    void Server::render() {
        std::string function = "Fitsd::Server::render";
        std::stringstream message;
        std::stringstream keys;
        double tnow = now();

        {
        const std::lock_guard<std::mutex> lock(this->keywords_mutex);

        for (auto &key : this->keywords) {
            std::string value;
            std::string reason;

            if (key.sampletime == 0) {
                reason = (key.lasterror.empty() ? "no sample" : key.lasterror);
            }
            else if (tnow - key.sampletime > key.max_age) {
                std::stringstream why;
                why << std::fixed << std::setprecision(1) << "latest sample is " << (tnow - key.sampletime)
                    << " s old, max_age is " << key.max_age << " s";
                if (!key.lasterror.empty()) why << "; " << key.lasterror;
                reason = why.str();
            }
            else format_value(key, value, reason);

            if (reason.empty()) {
                keys << key.keyword << "=" << value;
                if (!key.comment.empty()) keys << "//" << key.comment;
                keys << "\n";
            }

            bool is_stale = !reason.empty();
            if (is_stale != key.is_stale) {
                message.str("");
                if (is_stale) message << key.keyword << " omitted: " << reason;
                else message << key.keyword << " restored";
                logwrite(function, message.str());
                key.is_stale = is_stale;
            }
        }
        }

        keys << "TELEMUT=" << isot_from_unix(tnow) << "//[UTC] time telemetry keys were written\n";

        // write a temporary file in the same directory and rename it into place
        //
        std::string error;
        std::string tmpfile = this->telemkeys_file + ".tmp";
        {
            std::ofstream out(tmpfile, std::ios::trunc);
            out << keys.str();
            out.close();
            if (!out) error = "writing " + tmpfile + ": " + std::strerror(errno);
        }
        if (error.empty() && std::rename(tmpfile.c_str(), this->telemkeys_file.c_str()) != 0) {
            error = "renaming " + tmpfile + ": " + std::strerror(errno);
        }

        if (error != this->write_error) {
            if (error.empty()) logwrite(function, "writing " + this->telemkeys_file + " recovered");
            else logwrite(function, "ERROR " + error);
            this->write_error = error;
        }
    }
    /***** Fitsd::Server::render **********************************************/


    /***** Fitsd::Server::run *************************************************/
    /**
     * @brief      main loop, returns when is_running is cleared
     *
     * Write the file every cycle, and again whenever an MQTT message arrives
     * or the InfluxDB queries finish, so that keywords are current as soon as
     * they change. InfluxDB is queried on its own thread because a query can
     * take long enough to hold up an MQTT message. Each write heartbeats the
     * systemd watchdog, so a hung loop is restarted.
     *
     */
    void Server::run() {
        using clock = std::chrono::system_clock;
        const auto period = std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(this->cycle));

        // the first query is made here so that the first file has the InfluxDB keywords
        //
        this->query_influx();

        std::thread influx_thread;
        if (!this->buckets.empty()) influx_thread = std::thread(&Server::run_influx, this);

        auto next = clock::now();

        while (this->is_running) {
            // libmosquitto's thread retries a lost connection, but not a first
            // connection that failed, so keep trying that one here
            //
            if (this->mosq != nullptr && !this->is_mqtt_started) {
                this->is_mqtt_started = (mosquitto_reconnect_async(this->mosq) == MOSQ_ERR_SUCCESS);
            }

            this->render();
            Systemd::sd_notify_watchdog();

            // after falling behind, start over rather than trying to catch up
            //
            next += period;
            if (next < clock::now()) next = clock::now() + period;

            std::unique_lock<std::mutex> lock(this->wakeup_mutex);
            while (this->is_running) {
                if (!this->wakeup.wait_until(lock, next, [this] { return this->is_new_message; })) break;
                this->is_new_message = false;
                lock.unlock();
                this->render();
                Systemd::sd_notify_watchdog();
                lock.lock();
            }
        }

        if (influx_thread.joinable()) influx_thread.join();
    }
    /***** Fitsd::Server::run *************************************************/


    /***** Fitsd::Server::run_influx ******************************************/
    /**
     * @brief      InfluxDB thread, queries every cycle and wakes run()
     *
     * Returns when is_running is cleared, which is checked once per cycle.
     *
     */
    void Server::run_influx() {
        using clock = std::chrono::system_clock;
        const auto period = std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(this->cycle));
        auto next = clock::now() + period;

        while (this->is_running) {
            std::this_thread::sleep_until(next);
            if (!this->is_running) break;

            this->query_influx();

            {
            const std::lock_guard<std::mutex> lock(this->wakeup_mutex);
            this->is_new_message = true;
            this->wakeup.notify_one();
            }

            // after falling behind, start over rather than trying to catch up
            //
            next += period;
            if (next < clock::now()) next = clock::now() + period;
        }
    }
    /***** Fitsd::Server::run_influx ******************************************/


    /***** Fitsd::Server::connect_mqtt ****************************************/
    /**
     * @brief      start the MQTT client, if there are MQTT keywords
     * @return     ERROR or NO_ERROR
     *
     * Credentials, if the broker needs them, are read from the environment
     * variables FITSD_MQTT_USER and FITSD_MQTT_PASS. A broker that can't be
     * reached is not an error: the client's thread keeps trying, and the MQTT
     * keywords are omitted until it connects.
     *
     */
    long Server::connect_mqtt() {
        std::string function = "Fitsd::Server::connect_mqtt";
        std::stringstream message;

        if (this->topics.empty()) {
            logwrite(function, "no MQTTKEY entries, MQTT not used");
            return NO_ERROR;
        }

        mosquitto_lib_init();

        if ((this->mosq = mosquitto_new(nullptr, true, this)) == nullptr) {
            logwrite(function, "ERROR creating MQTT client: " + std::string(std::strerror(errno)));
            return ERROR;
        }

        const char* user = std::getenv("FITSD_MQTT_USER");
        const char* pass = std::getenv("FITSD_MQTT_PASS");
        if (user != nullptr && *user != '\0') mosquitto_username_pw_set(this->mosq, user, pass);

        mosquitto_connect_callback_set(this->mosq, on_connect);
        mosquitto_disconnect_callback_set(this->mosq, on_disconnect);
        mosquitto_message_callback_set(this->mosq, on_message);
        mosquitto_reconnect_delay_set(this->mosq, 1, 30, true);

        int ret = mosquitto_connect_async(this->mosq, this->mqtt_host.c_str(), this->mqtt_port, MQTT_KEEPALIVE);
        this->is_mqtt_started = (ret == MOSQ_ERR_SUCCESS);
        if (ret != MOSQ_ERR_SUCCESS) {
            message.str(""); message << "NOTICE: MQTT broker " << this->mqtt_host << ":" << this->mqtt_port << " not reached: "
                                     << (ret == MOSQ_ERR_ERRNO ? std::strerror(errno) : mosquitto_strerror(ret))
                                     << ", will keep trying";
            logwrite(function, message.str());
        }

        if ((ret = mosquitto_loop_start(this->mosq)) != MOSQ_ERR_SUCCESS) {
            logwrite(function, "ERROR starting MQTT thread: " + std::string(mosquitto_strerror(ret)));
            return ERROR;
        }

        return NO_ERROR;
    }
    /***** Fitsd::Server::connect_mqtt ****************************************/


    /***** Fitsd::Server::on_connect ******************************************/
    /**
     * @brief      MQTT callback, subscribes to the topics on each (re)connect
     * @param[in]  mosq  MQTT client
     * @param[in]  obj   pointer to the Server
     * @param[in]  rc    connection result, 0 on success
     *
     */
    void Server::on_connect(struct mosquitto* mosq, void* obj, int rc) {
        std::string function = "Fitsd::Server::on_connect";
        std::stringstream message;
        Server* server = static_cast<Server*>(obj);

        if (rc != 0) {
            std::string error = mosquitto_connack_string(rc);
            if (error != server->mqtt_error) {
                logwrite(function, "ERROR connecting to MQTT broker: " + error);
                server->mqtt_error = error;
            }
            return;
        }

        server->mqtt_error.clear();
        server->is_mqtt_connected = true;
        message.str(""); message << "connected to MQTT broker " << server->mqtt_host << ":" << server->mqtt_port;
        logwrite(function, message.str());

        for (const auto &topic : server->topics) {
            int ret = mosquitto_subscribe(mosq, nullptr, topic.c_str(), 0);
            if (ret != MOSQ_ERR_SUCCESS) {
                logwrite(function, "ERROR subscribing to " + topic + ": " + mosquitto_strerror(ret));
            }
        }
    }
    /***** Fitsd::Server::on_connect ******************************************/


    /***** Fitsd::Server::on_disconnect ***************************************/
    /**
     * @brief      MQTT callback, logs a lost connection once
     * @param[in]  mosq  MQTT client
     * @param[in]  obj   pointer to the Server
     * @param[in]  rc    0 if requested, otherwise the reason
     *
     */
    void Server::on_disconnect(struct mosquitto* mosq, void* obj, int rc) {
        std::string function = "Fitsd::Server::on_disconnect";
        Server* server = static_cast<Server*>(obj);

        if (!server->is_mqtt_connected) return;
        server->is_mqtt_connected = false;
        if (rc == 0) logwrite(function, "disconnected from MQTT broker");
        else logwrite(function, "lost connection to MQTT broker, will keep trying: " + std::string(mosquitto_strerror(rc)));
    }
    /***** Fitsd::Server::on_disconnect ***************************************/


    /***** Fitsd::Server::on_message ******************************************/
    /**
     * @brief      MQTT callback, stores the samples in a message and wakes run()
     * @param[in]  mosq  MQTT client
     * @param[in]  obj   pointer to the Server
     * @param[in]  msg   the message
     *
     * The payload is JSON. A keyword whose value can't be taken from this
     * message keeps its previous sample, which then ages out, and the reason
     * is reported when it is omitted.
     *
     */
    void Server::on_message(struct mosquitto* mosq, void* obj, const struct mosquitto_message* msg) {
        Server* server = static_cast<Server*>(obj);
        double received = now();
        std::string topic(msg->topic);
        const char* payload = static_cast<const char*>(msg->payload);
        nlohmann::json json = nlohmann::json::parse(payload, payload + msg->payloadlen, nullptr, false);
        bool is_used = false;

        {
        const std::lock_guard<std::mutex> lock(server->keywords_mutex);

        for (auto &key : server->keywords) {
            if (key.source != Keyword::Source::MQTT || key.topic != topic) continue;
            is_used = true;

            if (json.is_discarded()) { key.lasterror = "payload on " + topic + " is not JSON"; continue; }

            try {
                const nlohmann::json &item = lookup(json, key.jsonkey);
                std::string value;
                if (item.is_string())       value = item.get<std::string>();
                else if (item.is_boolean()) value = (item.get<bool>() ? "T" : "F");
                else if (item.is_number())  value = item.dump();
                else { key.lasterror = key.jsonkey + " is not a number, string or boolean"; continue; }

                double sampletime = received;
                if (!key.tskey.empty()) {
                    const nlohmann::json &ts = lookup(json, key.tskey);
                    if (!ts.is_number()) { key.lasterror = key.tskey + " is not a number"; continue; }
                    sampletime = ts.get<double>() * key.tsscale;
                }

                key.value = value;
                key.sampletime = sampletime;
                key.lasterror.clear();
            }
            catch (const nlohmann::json::exception &e) {
                key.lasterror = "payload on " + topic + ": " + e.what();
            }
        }
        }

        if (is_used) {
            const std::lock_guard<std::mutex> lock(server->wakeup_mutex);
            server->is_new_message = true;
            server->wakeup.notify_one();
        }
    }
    /***** Fitsd::Server::on_message ******************************************/


    /***** Fitsd::Server::shutdown ********************************************/
    /**
     * @brief      stop MQTT and remove the telemkeys file
     * @return     ERROR if the MQTT client was abandoned, otherwise NO_ERROR
     *
     * Removing the file keeps camerad from reading telemetry that is no longer
     * kept current. Under systemd, RuntimeDirectory= also removes it whenever
     * the service stops, including after a crash.
     *
     * Stopping the MQTT client waits for libmosquitto's thread, which can take
     * minutes, or forever with some libmosquitto versions, while it is
     * reconnecting to a broker that can't be reached. The stop runs on its own
     * thread and is abandoned after MQTT_STOP_SEC so that the broker can never
     * keep fitsd from exiting or from removing the file. An abandoned client's
     * thread can still call back into this object, so the caller must then
     * exit without running destructors.
     *
     */
    long Server::shutdown() {
        std::string function = "Fitsd::Server::shutdown";
        long error = NO_ERROR;

        if (this->mosq != nullptr) {
            struct mosquitto* client = this->mosq;
            this->mosq = nullptr;
            std::promise<void> stopped;
            std::future<void> is_stopped = stopped.get_future();
            std::thread([client, stopped = std::move(stopped)]() mutable {
                mosquitto_disconnect(client);
                mosquitto_loop_stop(client, false);
                mosquitto_destroy(client);
                mosquitto_lib_cleanup();
                stopped.set_value();
            }).detach();

            if (is_stopped.wait_for(std::chrono::seconds(MQTT_STOP_SEC)) == std::future_status::timeout) {
                logwrite(function, "NOTICE: MQTT client did not stop within " + std::to_string(MQTT_STOP_SEC) + " s, abandoned");
                error = ERROR;
            }
        }

        std::error_code ec;
        if (std::filesystem::remove(this->telemkeys_file, ec)) logwrite(function, "removed " + this->telemkeys_file);
        return error;
    }
    /***** Fitsd::Server::shutdown ********************************************/

}
