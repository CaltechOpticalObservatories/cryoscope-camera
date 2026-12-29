/**
 * @file    status_publisher.cpp
 * @brief   Camera::StatusPublisher, which publishes camerad status to MQTT
 * @author  David Hale <dhale@astro.caltech.edu>
 *
 * Each status item is a retained message on the topic <prefix>/<item>. Its
 * payload is a JSON object of the item's value(s) plus Timestamp, the unix
 * time in msec when the value last changed. An item is published only when
 * its value changes. Every item is published again on each (re)connection,
 * so the broker always holds the current value of each, and a new subscriber
 * receives all of them at once.
 *
 * <prefix>/online is true while camerad is connected. It is set false by
 * shutdown(), or by the broker, as this client's will, if the connection is
 * lost without a disconnect, so that a subscriber knows the other items are
 * no longer current. The will has no Timestamp.
 *
 */

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <future>
#include <sstream>
#include <thread>

#include <mosquitto.h>

#include "status_publisher.h"
#include "logentry.h"

namespace Camera {

    /***** Camera::now_ms *****************************************************/
    /**
     * @brief      current time
     * @return     unix time in msec
     *
     */
    static long long now_ms() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch()).count();
    }
    /***** Camera::now_ms *****************************************************/


    /***** Camera::StatusPublisher::StatusPublisher ***************************/
    /**
     * @brief      class constructor
     *
     */
    StatusPublisher::StatusPublisher() : port(1883), prefix("Cryoscope/camerad"), mosq(nullptr),
                                         is_started(false), is_connected(false), is_shutdown(false) {
    }
    /***** Camera::StatusPublisher::StatusPublisher ***************************/


    /***** Camera::StatusPublisher::connect ***********************************/
    /**
     * @brief      start the MQTT client, if there is a host
     * @return     ERROR or NO_ERROR
     *
     * Credentials, if the broker needs them, are read from the environment
     * variables CAMERAD_MQTT_USER and CAMERAD_MQTT_PASS. A broker that can't
     * be reached is not an error: the client keeps trying, and the items are
     * published when it connects.
     *
     */
    long StatusPublisher::connect() {
        std::string function = "Camera::StatusPublisher::connect";
        std::stringstream message;

        if (this->host.empty()) {
            logwrite(function, "no MQTT_HOST, status not published");
            return NO_ERROR;
        }

        mosquitto_lib_init();

        if ((this->mosq = mosquitto_new(nullptr, true, this)) == nullptr) {
            logwrite(function, "ERROR creating MQTT client: " + std::string(std::strerror(errno)));
            return ERROR;
        }

        const char* user = std::getenv("CAMERAD_MQTT_USER");
        const char* pass = std::getenv("CAMERAD_MQTT_PASS");
        if (user != nullptr && *user != '\0') mosquitto_username_pw_set(this->mosq, user, pass);

        // the broker publishes this if the connection is lost without a disconnect
        //
        const std::string will_topic = this->prefix + "/online";
        const std::string will = nlohmann::json{{"online", false}}.dump();
        int ret = mosquitto_will_set(this->mosq, will_topic.c_str(), static_cast<int>(will.size()), will.c_str(), 1, true);
        if (ret != MOSQ_ERR_SUCCESS) {
            logwrite(function, "ERROR setting MQTT will: " + std::string(mosquitto_strerror(ret)));
            mosquitto_destroy(this->mosq);
            this->mosq = nullptr;
            return ERROR;
        }

        mosquitto_connect_callback_set(this->mosq, on_connect);
        mosquitto_disconnect_callback_set(this->mosq, on_disconnect);
        mosquitto_reconnect_delay_set(this->mosq, 1, 30, true);

        ret = mosquitto_connect_async(this->mosq, this->host.c_str(), this->port, MQTT_KEEPALIVE);
        this->is_started = (ret == MOSQ_ERR_SUCCESS);
        if (ret != MOSQ_ERR_SUCCESS) {
            message.str(""); message << "NOTICE: MQTT broker " << this->host << ":" << this->port << " not reached: "
                                     << (ret == MOSQ_ERR_ERRNO ? std::strerror(errno) : mosquitto_strerror(ret))
                                     << ", will keep trying";
            logwrite(function, message.str());
        }

        if ((ret = mosquitto_loop_start(this->mosq)) != MOSQ_ERR_SUCCESS) {
            logwrite(function, "ERROR starting MQTT thread: " + std::string(mosquitto_strerror(ret)));
            mosquitto_destroy(this->mosq);
            this->mosq = nullptr;
            return ERROR;
        }

        // libmosquitto's thread retries a lost connection, but not a first
        // connection that failed, so keep trying that one here
        //
        if (!this->is_started) std::thread(&StatusPublisher::retry, this).detach();

        return NO_ERROR;
    }
    /***** Camera::StatusPublisher::connect ***********************************/


    /***** Camera::StatusPublisher::retry *************************************/
    /**
     * @brief      retries a first connection that failed until one succeeds
     *
     */
    void StatusPublisher::retry() {
        while (!this->is_started) {
            std::this_thread::sleep_for(std::chrono::seconds(MQTT_RETRY_SEC));
            const std::lock_guard<std::mutex> lock(this->mosq_mutex);
            if (this->mosq == nullptr) return;
            this->is_started = (mosquitto_reconnect_async(this->mosq) == MOSQ_ERR_SUCCESS);
        }
    }
    /***** Camera::StatusPublisher::retry *************************************/


    /***** Camera::StatusPublisher::set ***************************************/
    /**
     * @brief      publish an item if its value changed
     * @param[in]  item   item name, the last part of its topic
     * @param[in]  value  JSON object of the item's value(s)
     *
     * The value is kept even when not connected, and is published on connect.
     *
     */
    void StatusPublisher::set(const std::string &item, const nlohmann::json &value) {
        if (this->host.empty()) return;

        const std::lock_guard<std::mutex> lock(this->items_mutex);

        auto it = this->items.find(item);
        if (it != this->items.end() && it->second.value == value) return;

        Item &entry = this->items[item];
        entry.value = value;
        entry.timestamp = now_ms();
        this->publish(item, entry);
    }
    /***** Camera::StatusPublisher::set ***************************************/


    /***** Camera::StatusPublisher::publish ***********************************/
    /**
     * @brief      publish one item, retained, if connected
     * @param[in]  item   item name, the last part of its topic
     * @param[in]  entry  the item's value(s) and timestamp
     *
     * The caller holds items_mutex.
     *
     */
    void StatusPublisher::publish(const std::string &item, const Item &entry) {
        std::string function = "Camera::StatusPublisher::publish";

        if (!this->is_connected) return;      // on_connect() publishes every item

        nlohmann::json payload = entry.value;
        payload["Timestamp"] = entry.timestamp;
        const std::string topic = this->prefix + "/" + item;
        const std::string message = payload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);

        int ret = mosquitto_publish(this->mosq, nullptr, topic.c_str(), static_cast<int>(message.size()),
                                    message.c_str(), 1, true);
        if (ret != MOSQ_ERR_SUCCESS && ret != MOSQ_ERR_NO_CONN) {
            logwrite(function, "ERROR publishing " + topic + ": " + mosquitto_strerror(ret));
        }
    }
    /***** Camera::StatusPublisher::publish ***********************************/


    /***** Camera::StatusPublisher::on_connect ********************************/
    /**
     * @brief      MQTT callback, publishes every item on each (re)connect
     * @param[in]  mosq  MQTT client
     * @param[in]  obj   pointer to the StatusPublisher
     * @param[in]  rc    connection result, 0 on success
     *
     */
    void StatusPublisher::on_connect(struct mosquitto* mosq, void* obj, int rc) {
        std::string function = "Camera::StatusPublisher::on_connect";
        StatusPublisher* publisher = static_cast<StatusPublisher*>(obj);

        const std::lock_guard<std::mutex> lock(publisher->items_mutex);

        if (publisher->is_shutdown) return;

        if (rc != 0) {
            std::string error = mosquitto_connack_string(rc);
            if (error != publisher->error) {
                logwrite(function, "ERROR connecting to MQTT broker: " + error);
                publisher->error = error;
            }
            return;
        }

        publisher->error.clear();
        publisher->is_connected = true;
        logwrite(function, "connected to MQTT broker " + publisher->host + ":" + std::to_string(publisher->port));

        Item &online = publisher->items["online"];
        online.value = {{"online", true}};
        online.timestamp = now_ms();

        for (const auto &[item, entry] : publisher->items) publisher->publish(item, entry);
    }
    /***** Camera::StatusPublisher::on_connect ********************************/


    /***** Camera::StatusPublisher::on_disconnect *****************************/
    /**
     * @brief      MQTT callback, stops publishing and logs a lost connection once
     * @param[in]  mosq  MQTT client
     * @param[in]  obj   pointer to the StatusPublisher
     * @param[in]  rc    0 if requested, otherwise the reason
     *
     */
    void StatusPublisher::on_disconnect(struct mosquitto* mosq, void* obj, int rc) {
        std::string function = "Camera::StatusPublisher::on_disconnect";
        StatusPublisher* publisher = static_cast<StatusPublisher*>(obj);

        const std::lock_guard<std::mutex> lock(publisher->items_mutex);

        if (!publisher->is_connected) return;
        publisher->is_connected = false;
        if (rc == 0) logwrite(function, "disconnected from MQTT broker");
        else logwrite(function, "lost connection to MQTT broker, will keep trying: " + std::string(mosquitto_strerror(rc)));
    }
    /***** Camera::StatusPublisher::on_disconnect *****************************/


    /***** Camera::StatusPublisher::shutdown **********************************/
    /**
     * @brief      publish online false and stop the MQTT client
     * @return     ERROR if the client was abandoned, otherwise NO_ERROR
     *
     * Stopping the client waits for libmosquitto's thread, which can take
     * minutes, or forever with some libmosquitto versions, while it is
     * reconnecting to a broker that can't be reached. The stop runs on its own
     * thread and is abandoned after MQTT_STOP_SEC so that the broker can never
     * keep camerad from exiting. An abandoned client's thread can still call
     * back into this object, so the caller must then exit without running
     * destructors.
     *
     */
    long StatusPublisher::shutdown() {
        std::string function = "Camera::StatusPublisher::shutdown";

        const std::lock_guard<std::mutex> lock(this->mosq_mutex);

        if (this->mosq == nullptr) return NO_ERROR;

        {
        const std::lock_guard<std::mutex> items_lock(this->items_mutex);
        Item &online = this->items["online"];
        online.value = {{"online", false}};
        online.timestamp = now_ms();
        this->publish("online", online);
        this->is_connected = false;
        this->is_shutdown = true;
        }

        // items_mutex must be released first: the MQTT thread can be waiting
        // for it in a callback, and mosquitto_loop_stop() waits for that thread
        //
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
            return ERROR;
        }
        logwrite(function, "disconnected from MQTT broker");
        return NO_ERROR;
    }
    /***** Camera::StatusPublisher::shutdown **********************************/

}
