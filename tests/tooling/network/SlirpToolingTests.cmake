# SPDX-License-Identifier: GPL-2.0-or-later

if(UML_BUILD_NETWORK_PROVIDER)
    # Each probe drives the provider's test variant from its own executable.
    set(_uml_slirp_probe_targets
        uml_slirp_network_tests
        uml_slirp_forward_tests
        uml_slirp_forward_backlog_tests
        uml_slirp_reset_peer_tests
        uml_slirp_tcp_window_tests
        uml_slirp_tcp_liveness_tests
        uml_slirp_connect_failure_tests
        uml_slirp_icmp_tests
        uml_slirp_transmit_backpressure_tests
        uml_slirp_dns_tests
        uml_slirp_dead_peer_tests
        uml_slirp_counters_tests
        uml_slirp_full_buffer_hangup_tests
        uml_slirp_host_isolation_tests
        uml_slirp_guest_mac_tests
        uml_slirp_address_reset_tests
        uml_slirp_mdns_tests
    )
    set(_uml_slirp_probe_sources
        slirp_arp_probe.cpp
        slirp_forward_probe.cpp
        slirp_forward_backlog_probe.cpp
        slirp_reset_peer_probe.cpp
        slirp_tcp_window_probe.cpp
        slirp_tcp_liveness_probe.cpp
        slirp_connect_failure_probe.cpp
        slirp_icmp_probe.cpp
        slirp_transmit_backpressure_probe.cpp
        slirp_dns_probe.cpp
        slirp_dead_peer_probe.cpp
        slirp_counters_probe.cpp
        slirp_full_buffer_hangup_probe.cpp
        slirp_host_isolation_probe.cpp
        slirp_guest_mac_probe.cpp
        slirp_address_reset_probe.cpp
        slirp_mdns_probe.cpp
    )
    set(_uml_slirp_probe_tests
        slirp-network-arp
        slirp-network-forward-specification
        slirp-network-forward-backlog
        slirp-network-reset-peer
        slirp-network-tcp-window
        slirp-network-tcp-liveness
        slirp-network-connect-failure
        slirp-network-icmp
        slirp-network-transmit-backpressure
        slirp-network-dns
        slirp-network-dead-peer
        slirp-network-counters
        slirp-network-full-buffer-hangup
        slirp-network-host-isolation
        slirp-network-guest-mac
        slirp-network-address-reset
        slirp-network-mdns
    )
    # The dead-peer probe runs five connections one after the other. The
    # full-buffer probe runs nine scenarios, each under its own 20 s alarm
    # that names a stalled one, so its limit exceeds 9 x 20 s. The address
    # reset probe waits out an 8 s hold on the system's clock up to four
    # times. The mDNS probe bounds itself with a 60 s alarm.
    set(_uml_slirp_probe_timeouts
        30
        30
        30
        30
        30
        30
        30
        30
        30
        30
        60
        30
        240
        60
        60
        120
        90
    )
    foreach(
        _uml_slirp_target
        _uml_slirp_source
        _uml_slirp_test
        _uml_slirp_timeout
        IN
        ZIP_LISTS
            _uml_slirp_probe_targets
            _uml_slirp_probe_sources
            _uml_slirp_probe_tests
            _uml_slirp_probe_timeouts
    )
        add_executable(
            ${_uml_slirp_target}
            ${PROJECT_SOURCE_DIR}/tests/tooling/network/${_uml_slirp_source}
        )
        target_link_libraries(
            ${_uml_slirp_target}
            PRIVATE uml_network_provider_test_variant UML::ThirdPartySlirp
        )
        target_include_directories(
            ${_uml_slirp_target}
            PRIVATE ${PROJECT_SOURCE_DIR}/darwin/device/network/slirp
        )

        uml_add_tooling_test(
            NAME ${_uml_slirp_test}
            COMMAND ${_uml_slirp_target}
            LABELS network
            TIMEOUT ${_uml_slirp_timeout}
        )
    endforeach()
    # The counters probe also reads a real session record.
    target_link_libraries(uml_slirp_counters_tests PRIVATE UML::RuntimeSessionRecord)
endif()

if(UML_BUILD_NETWORK_PROVIDER AND UML_TARGET_MACOS)
    add_executable(
        uml_slirp_host_forward_tests
        ${PROJECT_SOURCE_DIR}/tests/tooling/network/slirp_host_forward_probe.cpp
    )
    target_link_libraries(uml_slirp_host_forward_tests PRIVATE UML::ThirdPartySlirp)

    foreach(
        _case
        IN
        ITEMS
            retire-tcp
            retire-udp
            reset
            cap
            cap-time-wait
            idle
            udp-rollback
            udp-cleanup
            udp-loopback
            udp-alternate-source
            udp-peer-cap
            udp-mixed-peers
            udp-overlap
    )
        set(_test slirp-host-forward-${_case})
        uml_add_tooling_test(
            NAME ${_test}
            COMMAND $<TARGET_FILE:uml_slirp_host_forward_tests> ${_case}
            LABELS network;slirp
            TIMEOUT 15
        )
        if(_case MATCHES "^udp-(mixed-peers|overlap)$")
            set_tests_properties(${_test} PROPERTIES SKIP_RETURN_CODE 77)
        endif()
    endforeach()
endif()
