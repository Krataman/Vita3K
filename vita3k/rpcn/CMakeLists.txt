add_library(
    rpcn
    STATIC
    include/rpcn/client.h
    include/rpcn/pb.h
    include/rpcn/types.h
    src/client.cpp
)

target_include_directories(rpcn PUBLIC include)
target_link_libraries(rpcn PRIVATE util ssl crypto)
if (WIN32)
    target_link_libraries(rpcn PRIVATE winsock)
endif()
