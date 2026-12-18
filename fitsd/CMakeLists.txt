# ----------------------------------------------------------------------------
# fitsd/CMakeLists.txt
# ----------------------------------------------------------------------------

cmake_minimum_required( VERSION 3.12 )

set( FITSD_DIR ${PROJECT_BASE_DIR}/fitsd )

add_compile_options( -Wall -O1 -std=c++17 -ggdb )

# ----------------------------------------------------------------------------
# The targets here need libraries that camerad does not, so they are not
# mandatory. If a library is not installed then the targets that need it
# are skipped and the rest of the repo still builds.
# ----------------------------------------------------------------------------
#
find_path( MOSQUITTO_INCLUDE_DIR mosquitto.h )
find_library( MOSQUITTO_LIB mosquitto )

if ( NOT MOSQUITTO_INCLUDE_DIR OR NOT MOSQUITTO_LIB )
    message( STATUS "libmosquitto was not found: skipping fitsd_test and fitsd.\n   Install libmosquitto-dev to build them." )
    return()
endif ()

# ----------------------------------------------------------------------------
# fitsd_test: bare-bones MQTT subscriber for testing
# ----------------------------------------------------------------------------
#
add_executable( fitsd_test
        ${FITSD_DIR}/fitsd_test.cpp
        )
target_include_directories( fitsd_test PRIVATE ${MOSQUITTO_INCLUDE_DIR} )
target_link_libraries( fitsd_test ${MOSQUITTO_LIB} )

# ----------------------------------------------------------------------------
# fitsd: telemetry keyword daemon, which also needs libcurl and nlohmann/json
# ----------------------------------------------------------------------------
#
find_package( CURL )
find_path( NLOHMANN_INCLUDE_DIR nlohmann/json.hpp )

if ( NOT CURL_FOUND OR NOT NLOHMANN_INCLUDE_DIR )
    message( STATUS "libcurl or nlohmann/json was not found: skipping fitsd.\n   Install libcurl4-openssl-dev and nlohmann-json3-dev to build it." )
    return()
endif ()

add_executable( fitsd
        ${FITSD_DIR}/fitsd.cpp
        ${FITSD_DIR}/fitsd_server.cpp
        )
target_include_directories( fitsd PRIVATE
        ${PROJECT_BASE_DIR}/utils
        ${PROJECT_BASE_DIR}/common
        ${MOSQUITTO_INCLUDE_DIR}
        ${CURL_INCLUDE_DIRS}
        ${NLOHMANN_INCLUDE_DIR}
        )
target_link_libraries( fitsd
        logentry
        utilities
        ${MOSQUITTO_LIB}
        ${CURL_LIBRARIES}
        ${CMAKE_THREAD_LIBS_INIT}
        )
