set(ROOT ${CMAKE_CURRENT_LIST_DIR}/../../..)

idf_component_register(
  SRCS
    main.cpp
    test_data_embedded.cpp
    # the desktop test files, unchanged (everything except test_main / test_data_files)
    ${ROOT}/tests/test_stun.cpp
    ${ROOT}/tests/test_crypto.cpp
    ${ROOT}/tests/test_http.cpp
    ${ROOT}/tests/test_ws.cpp
    ${ROOT}/tests/test_sdp.cpp
    ${ROOT}/tests/test_json.cpp
    ${ROOT}/tests/test_negotiate.cpp
    ${ROOT}/tests/test_ice.cpp
    ${ROOT}/tests/test_ice_agent.cpp
    ${ROOT}/tests/test_pc.cpp
    ${ROOT}/tests/test_split.cpp
    # Push AV line (C1)
    ${ROOT}/tests/test_mp4.cpp
  INCLUDE_DIRS
    ${ROOT}/tests
  PRIV_REQUIRES
    wr
    wr_pushav
    esp_netif   # starts lwIP for the loopback ICE tests
    esp_event
  # tests/data files become arrays in flash (no filesystem needed).
  EMBED_FILES
    ${ROOT}/tests/data/chrome_offer.sdp
    ${ROOT}/tests/data/chrome_fragmented.mp4
  # Each TEST() registers itself from a static constructor, and nothing calls the
  # test functions by name. Without WHOLE_ARCHIVE the linker would see the test
  # objects as unused and drop them -> "0 tests".
  WHOLE_ARCHIVE
)
