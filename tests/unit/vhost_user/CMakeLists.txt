# SPDX-License-Identifier: GPL-2.0-or-later
add_executable(uml_delayed_answer_device_tests delayed_answer_device_tests.cpp)
target_link_libraries(uml_delayed_answer_device_tests PRIVATE UML::DelayedAnswerDevice)
uml_add_unit_test(NAME delayed-answer-device
    COMMAND uml_delayed_answer_device_tests
    LABELS vhost-user
)

# A device that holds requests across a guest's suspend, behind the real
# transport. The front end it needs is the GPU tests', so their support header
# and the GPU protocol header it includes are on the path.
add_executable(uml_vhost_user_held_requests_tests held_requests_tests.cpp)
target_include_directories(
    uml_vhost_user_held_requests_tests
    BEFORE
    PRIVATE ${PROJECT_SOURCE_DIR}/tests/unit/gpu ${PROJECT_SOURCE_DIR}/darwin/device/gpu
)
target_link_libraries(uml_vhost_user_held_requests_tests PRIVATE UML::VhostUserTransport)
uml_add_unit_test(NAME vhost-user-held-requests
    COMMAND uml_vhost_user_held_requests_tests
    LABELS vhost-user
)

# The server's wait for a backend request's acknowledgement, on the transport
# built with a clock the test moves.
add_executable(uml_vhost_user_backend_wait_tests backend_wait_tests.cpp)
target_include_directories(
    uml_vhost_user_backend_wait_tests
    BEFORE
    PRIVATE ${PROJECT_SOURCE_DIR}/tests/unit/gpu ${PROJECT_SOURCE_DIR}/darwin/device/gpu
)
target_link_libraries(uml_vhost_user_backend_wait_tests PRIVATE uml_vhost_user_wait_test_variant)
uml_add_unit_test(NAME vhost-user-backend-wait
    COMMAND uml_vhost_user_backend_wait_tests
    LABELS vhost-user
)

# The in-process service around a device that posts work from its own thread:
# the transport blocks while it is idle, and every kind of work reaches the
# guest through the device's event descriptor alone.
add_executable(uml_vhost_user_idle_transport_tests idle_transport_tests.cpp)
target_include_directories(
    uml_vhost_user_idle_transport_tests
    BEFORE
    PRIVATE ${PROJECT_SOURCE_DIR}/tests/unit/gpu ${PROJECT_SOURCE_DIR}/darwin/device/gpu
)
target_link_libraries(uml_vhost_user_idle_transport_tests PRIVATE UML::VhostUserTransport)
uml_add_unit_test(NAME vhost-user-idle-transport
    COMMAND uml_vhost_user_idle_transport_tests
    TIMEOUT 120
    LABELS vhost-user
)

# The request gate's hold that waits for the guest's requests to be quiet, and
# what the server tells the gate of the requests its device still owes an
# answer: the gate alone, then the real transport with a device that defers.
add_executable(uml_vhost_user_request_gate_quiet_tests request_gate_quiet_tests.cpp)
target_include_directories(
    uml_vhost_user_request_gate_quiet_tests
    BEFORE
    PRIVATE ${PROJECT_SOURCE_DIR}/tests/unit/gpu ${PROJECT_SOURCE_DIR}/darwin/device/gpu
)
target_link_libraries(uml_vhost_user_request_gate_quiet_tests PRIVATE UML::VhostUserTransport)
uml_add_unit_test(NAME vhost-user-request-gate-quiet
    COMMAND uml_vhost_user_request_gate_quiet_tests
    TIMEOUT 120
    LABELS vhost-user
)

# The end of a process stops its device services at one bound: a thread that
# ends is joined, and one whose device does not return is detached at the
# bound, which the object's destructor and a later stop() do not wait for.
add_executable(uml_vhost_user_service_exit_tests service_exit_tests.cpp)
target_include_directories(
    uml_vhost_user_service_exit_tests
    BEFORE
    PRIVATE ${PROJECT_SOURCE_DIR}/tests/unit/gpu ${PROJECT_SOURCE_DIR}/darwin/device/gpu
)
target_link_libraries(uml_vhost_user_service_exit_tests PRIVATE UML::VhostUserTransport)
uml_add_unit_test(
    NAME vhost-user-service-exit
    COMMAND uml_vhost_user_service_exit_tests
    TIMEOUT 60
    LABELS vhost-user
)

add_executable(uml_vhost_user_service_start_tests service_start_tests.cpp)
target_include_directories(
    uml_vhost_user_service_start_tests
    BEFORE
    PRIVATE ${PROJECT_SOURCE_DIR}/tests/unit/gpu ${PROJECT_SOURCE_DIR}/darwin/device/gpu
)
target_link_libraries(uml_vhost_user_service_start_tests PRIVATE uml_vhost_user_wait_test_variant)
uml_add_unit_test(
    NAME vhost-user-service-start
    COMMAND uml_vhost_user_service_start_tests
    TIMEOUT 20
    LABELS vhost-user
)
