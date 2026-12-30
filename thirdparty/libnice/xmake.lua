package("libnice")
    set_kind("library")
    set_homepage("https://libnice.freedesktop.org/")
    set_description("libnice is an implementation of the IETF's Interactive Connectivity Establishment (ICE) standard")
    set_license("LGPL-2.1-or-later")

    add_urls("https://gitlab.freedesktop.org/libnice/libnice/-/archive/$(version)/libnice-$(version).tar.gz")
    add_versions("0.1.24", "1da5ac13ed5d4e175e0d2d46ad3748c6635244f8f3eb2b8e31578ef59aa2ddce")
    add_patches("0.1.24", path.join(os.scriptdir(), "patches", "relay_upgrade_0.1.24.patch"),
        "81c7acc267a044fd6d0053f0c4d0bbdc414d1032b0e51e072a7e93e8bf85bc7a")
    add_patches("0.1.24", path.join(os.scriptdir(), "patches", "turn_close_receive_0.1.24.patch"),
        "87e061a6d41c322827bbe7138707df546cd70b9c228d689d0edf5462370df578")
    add_patches("0.1.24", path.join(os.scriptdir(), "patches", "multi_stun_0.1.24.patch"),
        "a098c4e52379bb8f3067f4c65c1a48748b6dfb515f667a1d1d931744062e381b")
    add_patches("0.1.24", path.join(os.scriptdir(), "patches", "udp_punch_0.1.24.patch"),
        "569870d7fb948c1696bb93cf89cbbd8a189eac6df7631c4b87333e344f7c29e0")
    add_patches("0.1.24", path.join(os.scriptdir(), "patches", "direct_peer_0.1.24.patch"),
        "314656b6d7ac276e867be3c308fc6f49255feae0aff9006861b0cd2ec110a774")
    add_patches("0.1.24", path.join(os.scriptdir(), "patches", "relay_ready_0.1.24.patch"),
        "4da37e42ebe8f02229c704e83e002747b483acca09b0fc7d0c5233783d87c1dc")
    add_patches("0.1.24", path.join(os.scriptdir(), "patches", "relay_diagnostics_0.1.24.patch"),
        "768eaf00e5e0c9c0a8ca4b00af3a3fba5ce6ec92708ef7904dae4dea388d6981")
    add_patches("0.1.24", path.join(os.scriptdir(), "patches", "turn_udp_route_0.1.24.patch"),
        "13a325a6a178dde1aaa75181e21213530c9e794c52d5f74a592365191714d087")
    add_patches("0.1.24", path.join(os.scriptdir(), "patches", "relay_protocol_0.1.24.patch"),
        "835f3f747d294e5c337e8ee602e1d806bab4a25f193c9b9b27d52b7e90fd4816")
    add_patches("0.1.24", path.join(os.scriptdir(), "patches", "turn_channel_bind_0.1.24.patch"),
        "6493c258143c6a34e34aa78d046959d10c83c2da5db509768ec883feeebf9daf")
    add_patches("0.1.24", path.join(os.scriptdir(), "patches", "proxy_turn_0.1.24.patch"),
        "cb1baa00bcd7088f72dd50cb04c07df6d1fd45a38d6c5060b0c321ffbd21c6d5")
    add_patches("0.1.24", path.join(os.scriptdir(), "patches", "direct_recheck_0.1.24.patch"),
        "ca0dac76c65e24eae942b5d4084a86704e66caec6e19bbbd78e5608ee815e643")
    add_patches("0.1.24", path.join(os.scriptdir(), "patches", "reconnect_path_0.1.24.patch"),
        "b10d6ccb0213a5a908b1d2bf8ba07fbee1ffc37cdc30586c29324d0a0f9355d3")
    add_patches("0.1.24", path.join(os.scriptdir(), "patches", "ice_startup_0.1.24.patch"),
        "d9f505276e2e9c396b9f20809e23630ccfbb22df3d0a7a3186e6446529452975")
    add_patches("0.1.24", path.join(os.scriptdir(), "patches", "relay_retry_0.1.24.patch"),
        "4afbe1a6639ca00f482d7aceecca54e5a8ab2e022a170a8aea20c8d72074237f")
    add_configs("relay_retry_revision", {description = "Bounded relay renomination and ICE RTT", default = "4afbe1a6639c", type = "string", readonly = true})
    add_configs("ice_startup_revision", {description = "Staged TURN gathering and early ICE checks", default = "d9f505276e2e", type = "string", readonly = true})
    add_configs("reconnect_path_revision", {description = "Direct ICE path hints", default = "b10d6ccb0213", type = "string", readonly = true})
    add_configs("direct_recheck_revision", {description = "Bounded direct ICE rechecks", default = "ca0dac76c65e", type = "string", readonly = true})
    add_configs("proxy_turn_tls_v2", {description = "Preserve TURN authority through TCP proxies", default = true, type = "boolean", readonly = true})
    add_configs("turn_channel_bind", {description = "Bound TURN channel renewal and authentication retries", default = true, type = "boolean", readonly = true})
    add_configs("relay_protocol", {description = "Report the selected local TURN transport", default = true, type = "boolean", readonly = true})
    add_configs("turn_udp_system_route_revision", {description = "Component-scoped TURN UDP gathering and relay transport selection", default = "3", type = "string", readonly = true})
    if is_plat("iphoneos", "android", "harmony") then
        add_patches("0.1.24", path.join(os.scriptdir(), "patches", "mobile_dual_stack_0.1.24.patch"),
            "3e56cc756ac28b31f0ce5f9c82272d518716315c4056eb3c064cba6a2028f2c6")
        add_configs("mobile_dual_stack_revision", {description = "Mobile dual-stack ICE checks", default = "3e56cc756ac2", type = "string", readonly = true})
    end
    if is_plat("windows", "linux", "macosx") then
        add_patches("0.1.24", path.join(os.scriptdir(), "patches", "desktop_wired_preference_0.1.24.patch"),
            "d1db779e29c029209720905a21f1c397b1cd14455fa1f846a9eea416773d1b18")
        add_configs("desktop_wired_preference", {description = "Prefer Ethernet for direct ICE candidates", default = true, type = "boolean", readonly = true})
    end
    add_patches("0.1.24", path.join(os.scriptdir(), "patches", "multi_exit_0.1.24.patch"),
        "2f72f0df29463b613df0df8f802c9855fedf975cdc4852ed98b02e16db1ffc03")
    add_patches("0.1.24", path.join(os.scriptdir(), "patches", "ice_failure_0.1.24.patch"),
        "28dd85afa65d95f5f4b32b91760176645c6ae2850e86e3d4d6d1633d95c13853")
    add_configs("ice_failure_revision", {description = "ICE failure diagnostics", default = "28dd85afa65d", type = "string", readonly = true})
    add_configs("multi_exit_revision", {description = "Interleave ICE checks across observed exits", default = "2f72f0df2946", type = "string", readonly = true})
    if is_plat("macosx", "iphoneos") then
        add_patches("0.1.24", path.join(os.scriptdir(), "patches", "apple_sockaddr_length_0.1.24.patch"),
            "66a3e346b893efda9e22fb56c5bf7563c60f67f28284b1065f664da8ee6bc27c")
        add_configs("apple_sockaddr_length_revision", {description = "Initialize IPv4 and IPv6 socket address lengths on Apple platforms", default = "66a3e346b893", type = "string", readonly = true})
    end
    if is_plat("macosx") then
        add_frameworks("SystemConfiguration", "CoreFoundation")
        add_configs("macos_stun_dns_revision", {description = "Resolve synthetic STUN answers on the bound interface", default = "10300801b7de", type = "string", readonly = true})
    end
    if is_plat("windows") then
        add_configs("windows_tun_filter_revision", {description = "Filter Windows ICE candidates by adapter name, driver and address", default = "1", type = "string", readonly = true})
    end
    add_configs("relay_ready_revision", {description = "Nominated relay readiness and blocker diagnostics", default = "2", type = "string", readonly = true})
    add_configs("direct_peer_ipv6", {description = "Pinned IPv6 peer and link-local scope", default = true, type = "boolean", readonly = true})
    add_configs("direct_peer", {description = "Pinned LAN peer address boundary", default = true, type = "boolean", readonly = true})
    add_configs("udp_punch_revision", {description = "MiniRTC bounded UDP punch backend", default = "1", type = "string", readonly = true})
    add_configs("turn_close_receive", {description = "Receive TURN replies while closing streams", default = true, type = "boolean", readonly = true})
    -- Include the extension in the package identity to invalidate old binaries.
    add_configs("relay_upgrade", {description = "MiniRTC negotiated relay upgrade extension", default = true, type = "boolean", readonly = true})
    add_configs("multi_stun", {description = "Same-socket multi-endpoint STUN discovery", default = true, type = "boolean", readonly = true})

    add_deps("meson~host", "pkgconf", {host = true})
    add_deps("glib 2.84.1", "openssl3 3.3.2")
    if not is_plat("iphoneos", "android", "harmony") then
        add_deps("gupnp-igd 1.6.0", {system = false, configs = {shared = false}})
    end
    if is_plat("iphoneos") then
        -- Invalidate iOS archives previously built with UPnP enabled.
        add_configs("ios_upnp_disabled", {default = true, type = "boolean", readonly = true,
            description = "Build iOS ICE without UPnP discovery and port mapping"})
    end

    add_configs("include_virtual_interfaces", {description = "Gather candidates from VPN/TUN interfaces", default = false, type = "boolean"})

    on_load(function (package)
        if package:config("include_virtual_interfaces") then return end
        if package:is_plat("macosx") then
            package:add("patches", "0.1.24", path.join(os.scriptdir(), "patches", "macos_stun_dns_0.1.24.patch"),
                "10300801b7de42974c822e03596765390d8e17a7b4e70ef8dc150e1f7ec34e4f")
        elseif package:is_plat("windows") then
            package:add("patches", "0.1.24", path.join(os.scriptdir(), "patches", "windows_tun_filter_0.1.24.patch"),
                "08095af9205f716f1cfcbc5cbfb8588481fdf2a9332bddc1fd7d016a53166f08")
        end
    end)

    on_install(function (package)
        -- libnice 0.1.24 still requests the older pkg-config API name.
        -- GUPnP IGD 1.6 retains the C API used by libnice and uses libsoup 3.
        io.replace("meson.build", "dependency('gupnp-igd-1.0',",
            "dependency('gupnp-igd-1.6',", {plain = true})
        if package:is_plat("windows") then
            io.replace("meson.build",
                "syslibs += [cc.find_library('ws2_32')]",
                "syslibs += [cc.find_library('ws2_32')]\n  syslibs += [cc.find_library('crypt32')]",
                {plain = true})
        end

        local  configs = {
            "-Ddefault_library=static",
            "-Dgstreamer=disabled",
            "-Dexamples=disabled",
            "-Dtests=disabled",
            "-Dgtk_doc=disabled",
            "-Dcrypto-library=openssl",
            "-Dintrospection=disabled",
            package:is_plat("iphoneos", "android", "harmony") and "-Dgupnp=disabled" or "-Dgupnp=enabled"
        }

        if not package:config("include_virtual_interfaces") then
            local prefixes = "docker,veth,virbr,vnet,utun,tun,tap,wg,Wintun,WireGuard,Tailscale,tailscale,ZeroTier,zerotier"
            if package:is_plat("windows") then
                prefixes = prefixes .. ",Meta Tunnel,Mihomo,Clash,sing-tun"
            end
            table.insert(configs, "-Dignored-network-interface-prefix=" .. prefixes)
        end

        if package:is_plat("macosx", "iphoneos") then
            io.replace("socket/udp-bsd.c",
                "#endif\n\n  if (recv_tos) {",
                [[#endif

#if defined(__APPLE__) && defined(IP_BOUND_IF) && defined(IPV6_BOUND_IF)
  /* A source-address bind alone can still follow a utun default route on
   * Apple platforms. Pin each ICE socket to the interface that owns its
   * candidate address, matching the Windows IP_UNICAST_IF behavior above. */
  if (addr) {
    guint if_index = nice_interfaces_get_if_index_by_addr (addr);
    if (if_index) {
      guint level = nice_address_ip_version (addr) == 6 ? IPPROTO_IPV6 : IPPROTO_IP;
      guint optname = nice_address_ip_version (addr) == 6 ? IPV6_BOUND_IF : IP_BOUND_IF;
      GError *gerr = NULL;
      if (!g_socket_set_option (gsock, level, optname, if_index, &gerr)) {
        nice_debug ("Could not bind Apple socket to interface: %s", gerr->message);
        g_clear_error (&gerr);
      }
    }
  }
#endif

  if (recv_tos) {]],
                {plain = true})
        end

        local opt = {}
        if package:is_plat("harmony") then
            opt.host_machine = "system = 'linux'\ncpu_family = 'aarch64'\ncpu = 'aarch64'\nendian = 'little'"
        end
        import("package.tools.meson").install(package, configs, opt)
    end)

    on_test(function (package)
        assert(package:has_cfuncs("nice_agent_new", {includes = "nice/agent.h"}))
    end)
