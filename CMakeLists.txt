cmake_minimum_required(VERSION 4.1.2)
execute_process(
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/version.sh"
        OUTPUT_VARIABLE PHUAMQP_VERSION
        OUTPUT_STRIP_TRAILING_WHITESPACE
        COMMAND_ERROR_IS_FATAL ANY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/VERSION"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/version.sh")
project(php_uamqp VERSION "${PHUAMQP_VERSION}")

set(CMAKE_CXX_STANDARD 14)

add_executable(php_uamqp
        src/AmqpValueBodyDecoder.cpp
        src/AmqpValueBodyDecoder.h
        src/AmqpValueDecoder.cpp
        src/AmqpValueDecoder.h
        src/Connection.cpp
        src/Connection.h
        src/Consumer.cpp
        src/Consumer.h
        src/main.cpp
        src/Message.cpp
        src/Message.h
        src/Producer.cpp
        src/Producer.h
        src/Session.cpp
        src/Session.h)

target_compile_definitions(php_uamqp PRIVATE PHUAMQP_VERSION="${PHUAMQP_VERSION}")
