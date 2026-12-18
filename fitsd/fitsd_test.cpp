/**
 * @file    fitsd_test.cpp
 * @brief   bare-bones MQTT subscriber for testing the fitsd pub/sub side
 *
 * Subscribes to one or more topics on an MQTT broker and prints each message
 * received to stdout as "<topic> <payload>", until Ctrl-C. If the broker
 * requires credentials then they are read from the environment variables
 * FITSD_MQTT_USER and FITSD_MQTT_PASS.
 *
 */

#include <mosquitto.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

constexpr std::string_view usage() {
  return "usage: fitsd_test [-h hostname] [-p port] [topic ...]\n"
         "       default hostname=localhost port=1883 topic=#\n";
}

/***** on_connect ************************************************************/
/**
 * @brief  subscribe to the topics on each (re)connect
 * @param  mosq  mosquitto client instance
 * @param  obj   pointer to the vector of topics
 * @param  rc    connection result, 0 on success
 *
 */
void on_connect( struct mosquitto* mosq, void* obj, int rc ) {
  if ( rc != 0 ) {
    std::cerr << "ERROR connecting: " << mosquitto_connack_string( rc ) << "\n";
    return;
  }
  auto topics = static_cast<std::vector<std::string>*>( obj );
  for ( const auto &topic : *topics ) {
    int ret = mosquitto_subscribe( mosq, nullptr, topic.c_str(), 0 );
    if ( ret != MOSQ_ERR_SUCCESS ) {
      std::cerr << "ERROR subscribing to " << topic << ": " << mosquitto_strerror( ret ) << "\n";
    }
    else std::cerr << "subscribed to " << topic << "\n";
  }
}
/***** on_connect ************************************************************/


/***** on_message ************************************************************/
/**
 * @brief  print each message received as "<topic> <payload>"
 * @param  mosq  mosquitto client instance
 * @param  obj   unused
 * @param  msg   the message received
 *
 */
void on_message( struct mosquitto* mosq, void* obj, const struct mosquitto_message* msg ) {
  std::cout << msg->topic << " "
            << std::string( static_cast<const char*>( msg->payload ), msg->payloadlen ) << std::endl;
}
/***** on_message ************************************************************/


int main( int argc, char *argv[] ) {
  std::string hostname = "localhost";
  int port = 1883;
  std::vector<std::string> topics;

  try {
  for ( int i=1; i<argc; ++i ) {
    if ( argv[i][0] == '-' ) {
      switch ( argv[i][1] ) {
        case 'h' : if ( i+1 < argc ) hostname = argv[++i];
                   else { std::cout << usage(); return 1; }
                   break;
        case 'p' : if ( i+1 < argc ) port = std::stoi( argv[++i] );
                   else { std::cout << usage(); return 1; }
                   break;
        default:   std::cout << usage();
                   return 0;
      }
    } else topics.push_back( argv[i] );
  }
  }
  catch (...) { std::cout << usage(); return 1; }

  if ( topics.empty() ) topics.push_back( "#" );

  mosquitto_lib_init();

  struct mosquitto* mosq = mosquitto_new( nullptr, true, &topics );
  if ( mosq == nullptr ) {
    std::cerr << "ERROR creating mosquitto client: " << std::strerror( errno ) << "\n";
    mosquitto_lib_cleanup();
    return 1;
  }

  // credentials only if set in the environment
  //
  const char* user = std::getenv( "FITSD_MQTT_USER" );
  const char* pass = std::getenv( "FITSD_MQTT_PASS" );
  if ( user != nullptr ) mosquitto_username_pw_set( mosq, user, pass );

  mosquitto_connect_callback_set( mosq, on_connect );
  mosquitto_message_callback_set( mosq, on_message );

  int ret = mosquitto_connect( mosq, hostname.c_str(), port, 60 );
  if ( ret != MOSQ_ERR_SUCCESS ) {
    std::cerr << "ERROR connecting to " << hostname << ":" << port << ": " << mosquitto_strerror( ret ) << "\n";
    mosquitto_destroy( mosq );
    mosquitto_lib_cleanup();
    return 1;
  }

  // runs until Ctrl-C, reconnecting if the connection is lost,
  // and returns only on an error it can't recover from
  //
  ret = mosquitto_loop_forever( mosq, -1, 1 );
  std::cerr << "ERROR: " << mosquitto_strerror( ret ) << "\n";

  mosquitto_destroy( mosq );
  mosquitto_lib_cleanup();
  return 1;
}
