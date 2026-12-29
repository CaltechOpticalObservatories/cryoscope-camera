/**
 * @file    fitsd.cpp
 * @brief   this is the main fitsd server, the telemetry keyword daemon
 * @details reads the configuration file, starts logging and MQTT, then runs
 *          the main loop until SIGINT or SIGTERM
 * @author  David Hale <dhale@astro.caltech.edu>
 *
 * Usage: fitsd [--foreground] -f <config-file>
 *
 */

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <thread>

#include "daemonize.h"
#include "sd_notify.h"
#include "fitsd.h"

Fitsd::Server server;

std::string log_path;                  /// must set in config file
std::string log_tmzone;                /// can set in config file, default UTC if empty
std::string log_tostderr = "true";     /// can be overridden by config file


/** signal_handler ***********************************************************/
/**
 * @fn     signal_handler
 * @brief  handles ctrl-C and SIGTERM
 * @param  int signo
 * @return nothing
 *
 * Only clears the running flag, which the main loop checks at least once
 * per cycle.
 *
 */
void signal_handler(int signo) {
    switch (signo) {
        case SIGTERM:
        case SIGINT:
            server.is_running = false;
            break;
        default:
            break;
    }
}
/** signal_handler ***********************************************************/


/** new_log_day **************************************************************/
/**
 * @fn     new_log_day
 * @brief  start a new log file each day
 *
 */
void new_log_day() {
    while (true) {
        std::this_thread::sleep_for(std::chrono::seconds(nextday));
        close_log();
        init_log(Fitsd::DAEMON_NAME, log_path, log_tostderr, log_tmzone);
    }
}
/** new_log_day **************************************************************/


/** main *********************************************************************/
/**
 * @fn     main
 * @brief  the main function
 * @param  int argc, char** argv
 * @return 0 on normal exit, 1 on a startup error
 *
 */
int main(int argc, char **argv) {
    std::string function = "Fitsd::main";
    std::stringstream message;
    std::string cwd = std::filesystem::current_path().string();

    // Daemonize by default, but allow command line arg to keep it as
    // a foreground process
    //
    if (!cmdOptionExists(argv, argv + argc, "--foreground")) {
        logwrite(function, "starting daemon");
        Daemon::daemonize(Fitsd::DAEMON_NAME, cwd, "", "", "");
    }

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);

    // config file from "-f <filename>", or else the first argument that isn't an option
    //
    server.config.filename = getOptionArg(argc, argv, "-f");
    for (int i = 1; i < argc && server.config.filename.empty(); i++) {
        if (argv[i][0] != '-') server.config.filename = argv[i];
    }
    if (server.config.filename.empty()) {
        std::cerr << "usage: fitsd [--foreground] -f <config-file>\n";
        return 1;
    }

    try {
        server.config.read_config();
    }
    catch (const std::exception &e) {
        logwrite(function, "ERROR reading configuration file: " + std::string(e.what()));
        return 1;
    }

    // logging is configured before anything else so that it's all logged
    //
    for (int entry = 0; entry < server.config.n_rows; entry++) {
        const std::string &param = server.config.param[entry];
        const std::string &arg   = server.config.arg[entry];

        if (param == "LOGPATH") log_path = arg;

        if (param == "LOGSTDERR") {
            if (arg != "true" && arg != "false") {
                logwrite(function, "ERROR unknown LOGSTDERR=\"" + arg + "\": expected true|false");
                return 1;
            }
            log_tostderr = arg;
        }

        if (param == "TM_ZONE_LOG") {
            if (arg != "UTC" && arg != "local") {
                logwrite(function, "ERROR invalid TM_ZONE_LOG=" + arg + ": expected UTC|local");
                return 1;
            }
            log_tmzone = arg;
        }
    }

    if (log_path.empty()) {
        logwrite(function, "ERROR LOGPATH not specified in configuration file");
        return 1;
    }

    if (init_log(Fitsd::DAEMON_NAME, log_path, log_tostderr, log_tmzone) != 0) {
        std::cerr << get_timestamp(log_tmzone) << " (" << function << ") ERROR unable to initialize logging system\n";
        return 1;
    }
    std::thread(new_log_day).detach();

    message.str(""); message << server.config.n_rows << " lines read from " << server.config.filename;
    logwrite(function, message.str());

    curl_global_init(CURL_GLOBAL_DEFAULT);

    if (server.configure() != NO_ERROR || server.connect_mqtt() != NO_ERROR) {
        logwrite(function, "ERROR: unable to configure fitsd");
        curl_global_cleanup();
        return 1;
    }

    // notify systemd we are ready (no-op when not running under Type=notify)
    //
    Systemd::sd_notify_ready();
    logwrite(function, "running");

    server.run();

    logwrite(function, "received termination signal");
    long error = server.shutdown();
    curl_global_cleanup();
    logwrite(function, "exiting");

    // an abandoned MQTT client can still call back into server, so exit
    // without running the destructors that returning from main() runs
    //
    if (error != NO_ERROR) std::quick_exit(0);
    return 0;
}
/** main *********************************************************************/
