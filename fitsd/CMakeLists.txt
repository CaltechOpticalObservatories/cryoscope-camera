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
    message( STATUS "libmosquitto was not found: skipping fitsd_test.\n   Install libmosquitto-dev to build it." )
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
