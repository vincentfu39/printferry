idf_component_register(
  SRCS main.cpp usb_link.cpp uart_link.cpp net.cpp httpd.cpp plat.cpp ha.cpp
       ../core/util.cpp ../core/gcode_scan.cpp ../core/multipart.cpp ../core/printer.cpp ../core/testprint.cpp ../core/app.cpp ../core/stock.cpp ../core/custom.cpp ../core/api.cpp
  INCLUDE_DIRS . ../core
  PRIV_REQUIRES json mbedtls esp_http_server esp_http_client esp-tls esp_wifi esp_netif esp_event nvs_flash app_update mqtt fatfs vfs esp_driver_gpio esp_driver_uart esp_timer lwip bootloader_support
  EMBED_FILES ${CMAKE_BINARY_DIR}/index.html.gz)

set(WEB ${CMAKE_CURRENT_SOURCE_DIR}/../web)
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/index.html.gz
  COMMAND ${PYTHON} ${WEB}/build.py ${CMAKE_BINARY_DIR}/index.html.gz
  DEPENDS ${WEB}/index.html ${WEB}/style.css ${WEB}/app.js ${WEB}/en.js ${WEB}/build.py VERBATIM)
add_custom_target(xlb_web DEPENDS ${CMAKE_BINARY_DIR}/index.html.gz)
add_dependencies(${COMPONENT_LIB} xlb_web)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers -Wno-format-truncation -Wno-restrict)
if(CONFIG_FERRY_USB)
  foreach(c usb espressif__usb_host_cdc_acm espressif__usb_host_msc espressif__usb_host_ch34x_vcp espressif__usb_host_cp210x_vcp espressif__usb_host_ftdi_vcp)
    idf_component_optional_requires(PRIVATE ${c})
  endforeach()
endif()
