# Pure C++ router logic. No ESP-IDF headers: everything here also builds and
# runs on a PC (see tests/host).
idf_component_register(
    SRCS
        "src/ble_report_map.cpp"
        "src/dongle_link.cpp"
        "src/dongle_protocol.cpp"
        "src/hid_descriptor.cpp"
        "src/input_pipeline.cpp"
        "src/link_controller.cpp"
        "src/report_scheduler.cpp"
    INCLUDE_DIRS "include"
)
