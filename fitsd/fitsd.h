/**
 * @file    fitsd.h
 * @brief   include file for fitsd, the telemetry keyword daemon
 * @details fitsd gathers telemetry from InfluxDB and from MQTT into a file of
 *          FITS keywords, one KEYWORD=VALUE//COMMENT per line, which camerad
 *          reads at the start of each exposure.
 * @author  David Hale <dhale@astro.caltech.edu>
 *
 */

#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

#include <curl/curl.h>
#include <mosquitto.h>

#include "common.h"   // for NO_ERROR, ERROR
#include "config.h"
#include "logentry.h"

/***** Fitsd *****************************************************************/
/**
 * @namespace Fitsd
 * @brief     contains the telemetry keyword daemon
 *
 */
namespace Fitsd {

    const std::string DAEMON_NAME = "fitsd";   /// name used for logging

    constexpr long QUERY_TIMEOUT_MS = 2000;    /// per-query budget for InfluxDB in msec
    constexpr int  MQTT_KEEPALIVE   = 60;      /// MQTT keepalive in sec
    constexpr int  MQTT_STOP_SEC    = 2;       /// sec to wait for the MQTT client to stop at shutdown


    /***** Fitsd::Keyword *****************************************************/
    /**
     * @class  Keyword
     * @brief  one telemetry keyword: where it comes from and its latest sample
     *
     */
    class Keyword {
      public:
        enum class Source { INFLUX, MQTT };

        Source source;
        std::string keyword;      //!< FITS keyword, up to 8 characters
        double max_age;           //!< a sample older than this many seconds is stale
        double scale;             //!< a numeric value is multiplied by this
        std::string format;       //!< printf format for the value, or "isot" for a time
        std::string comment;      //!< FITS comment, may be empty

        std::string bucket;       //!< InfluxDB bucket
        std::string measurement;  //!< InfluxDB measurement
        std::string field;        //!< InfluxDB field
        std::string tagkey;       //!< InfluxDB tag key, empty for none
        std::string tagvalue;     //!< InfluxDB tag value

        std::string topic;        //!< MQTT topic
        std::string jsonkey;      //!< payload key, or a JSON pointer if it begins with "/"
        std::string tskey;        //!< payload key of the timestamp, empty to use receive time
        double tsscale;           //!< converts timestamp units to sec, 1 for s, 0.001 for ms

        std::string value;        //!< latest sample, as text
        double sampletime;        //!< unix time of the latest sample, 0 if none
        std::string lasterror;    //!< why the latest message gave no sample, if it didn't
        bool is_stale;            //!< last state logged, so that only transitions are logged

        Keyword() : source(Source::INFLUX), max_age(0), scale(1), tsscale(1),
                    sampletime(0), is_stale(false) { }
    };
    /***** Fitsd::Keyword *****************************************************/


    /***** Fitsd::Bucket ******************************************************/
    /**
     * @class  Bucket
     * @brief  one InfluxDB bucket and the single query that serves all of its keywords
     *
     */
    class Bucket {
      public:
        std::string name;             //!< bucket name
        std::string flux;             //!< Flux query for the latest sample of each keyword
        std::vector<size_t> keys;     //!< indices into Server::keywords
        std::string lasterror;        //!< last query error, empty if none, so only changes are logged
    };
    /***** Fitsd::Bucket ******************************************************/


    /***** Fitsd::Server ******************************************************/
    /**
     * @class  Server
     * @brief  gathers the telemetry and writes the telemkeys file
     *
     */
    class Server {
      public:
        Server();
        ~Server();

        Config config;                     //!< configuration file contents
        std::atomic<bool> is_running;      //!< cleared by the signal handler to exit

        long configure();                  /// apply the configuration file
        long connect_mqtt();               /// start the MQTT client, if there are MQTT keywords
        void run();                        /// main loop, returns when is_running is cleared
        long shutdown();                   /// stop MQTT and remove the telemkeys file

      private:
        std::string influx_url;            //!< InfluxDB base URL
        std::string influx_org;            //!< InfluxDB organization
        std::string influx_token;          //!< from FITSD_INFLUX_TOKEN
        std::string mqtt_host;             //!< MQTT broker host
        int mqtt_port;                     //!< MQTT broker port
        std::string telemkeys_file;        //!< the file camerad reads
        double cycle;                      //!< sec between InfluxDB queries and renders

        std::vector<Keyword> keywords;     //!< in configuration file order
        std::vector<Bucket> buckets;       //!< one per InfluxDB bucket used
        std::vector<std::string> topics;   //!< unique MQTT topics used
        std::mutex keywords_mutex;         //!< protects keywords, shared by run() and the MQTT and InfluxDB threads

        std::mutex wakeup_mutex;           //!< protects is_new_message
        std::condition_variable wakeup;    //!< signals that new samples arrived
        bool is_new_message;               //!< set by the MQTT and InfluxDB threads, cleared by run()

        CURL* curl;                        //!< reused for every InfluxDB query
        struct mosquitto* mosq;            //!< MQTT client, nullptr if MQTT is not used
        bool is_mqtt_started;              //!< set once a first connection has been made
        bool is_mqtt_connected;            //!< for logging connection changes only
        std::string mqtt_error;            //!< last refused connection, so a retry isn't logged again
        std::string write_error;           //!< last error writing telemkeys_file, empty if none

        long add_keyword(const std::string &param, const std::string &arg);
        void build_queries();
        void run_influx();
        void query_influx();
        void query_bucket(Bucket &bucket);
        void render();

        static void on_connect(struct mosquitto* mosq, void* obj, int rc);
        static void on_disconnect(struct mosquitto* mosq, void* obj, int rc);
        static void on_message(struct mosquitto* mosq, void* obj, const struct mosquitto_message* msg);
    };
    /***** Fitsd::Server ******************************************************/

}
/***** Fitsd *****************************************************************/
