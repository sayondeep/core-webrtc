set(SRC_DIRS_LIST "." "cluster-delegates" "../../common" "webrtc")
set(PRIV_INCLUDE_DIRS_LIST "." "cluster-delegates" "../../common" "webrtc")

idf_component_register(SRC_DIRS          ${SRC_DIRS_LIST}
                       PRIV_INCLUDE_DIRS  ${PRIV_INCLUDE_DIRS_LIST} "${ESP_MATTER_PATH}/examples/common/utils")

set_property(TARGET ${COMPONENT_LIB} PROPERTY CXX_STANDARD 17)
target_compile_options(${COMPONENT_LIB} PRIVATE "-DCHIP_HAVE_CONFIG_H")
# CoreRTC, IDF 6.2: its GCC enforces [[nodiscard]] on CHIP_ERROR, and the
# example's cluster delegates ignore a few returned errors. Kept as warnings.
target_compile_options(${COMPONENT_LIB} PRIVATE "-Wno-error=unused-result")
