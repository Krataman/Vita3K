add_library(np
    include/np/trophy/collection.h
    include/np/trophy/context.h
    include/np/trophy/trp_parser.h
    include/np/common.h
    include/np/functions.h
    include/np/state.h
    include/np/signaling.h
    include/np/basic.h
    include/np/matching2.h
    src/trophy/collection.cpp
    src/trophy/context.cpp
    src/trophy/trp_parser.cpp
    src/init.cpp
    src/rpcn.cpp
    src/ticket.cpp
    src/signaling.cpp
    src/basic.cpp
    src/matching2.cpp
)

target_include_directories(np PUBLIC include)
target_link_libraries(np PUBLIC mem rtc rpcn)
target_link_libraries(np PRIVATE io util pugixml::pugixml)
if (WIN32)
    target_link_libraries(np PRIVATE winsock)
endif()
