/**
 * @file    status_publisher.h
 * @brief   include file for Camera::StatusPublisher
 * @details publishes camerad status to an MQTT broker, one retained topic
 *          per status item
 * @author  David Hale <dhale@astro.caltech.edu>
 *
 */

#pragma once

#include <map>
#include <mutex>
#include <string>

#include <nlohmann/json.hpp>

#include "common.h"   // for NO_ERROR, ERROR

struct mosquitto;

namespace Camera {

    constexpr int MQTT_KEEPALIVE = 60;   /// MQTT keepalive in sec
    constexpr int MQTT_RETRY_SEC = 5;    /// sec between retries of a first connection that failed
    constexpr int MQTT_STOP_SEC  = 2;    /// sec to wait for the MQTT client to stop at shutdown

    /***** Camera::StatusPublisher ********************************************/
    /**
     * @class  StatusPublisher
     * @brief  publishes each status item to MQTT when its value changes
     *
     */
    class StatusPublisher {
      public:
        StatusPublisher();

        std::string host;                  //!< MQTT broker host, empty to not publish
        int port;                          //!< MQTT broker port
        std::string prefix;                //!< item topics are <prefix>/<item>

        long connect();                    /// start the MQTT client, if there is a host
        void set(const std::string &item, const nlohmann::json &value);  /// publish an item if its value changed
        long shutdown();                   /// publish online false and stop the MQTT client

      private:
        struct Item {
            nlohmann::json value;          //!< JSON object of the item's value(s)
            long long timestamp;           //!< unix time in msec when the value last changed
        };

        std::map<std::string, Item> items; //!< latest value of every item
        std::mutex items_mutex;            //!< protects items, is_connected, is_shutdown and error
        std::mutex mosq_mutex;             //!< protects mosq against shutdown() while retrying

        struct mosquitto* mosq;            //!< MQTT client, nullptr if MQTT is not used
        bool is_started;                   //!< set once a first connection has been made
        bool is_connected;                 //!< publish only while connected
        bool is_shutdown;                  //!< set by shutdown() so that a late connect publishes nothing
        std::string error;                 //!< last refused connection, so a retry isn't logged again

        void retry();
        void publish(const std::string &item, const Item &entry);
        static void on_connect(struct mosquitto* mosq, void* obj, int rc);
        static void on_disconnect(struct mosquitto* mosq, void* obj, int rc);
    };
    /***** Camera::StatusPublisher ********************************************/

}
