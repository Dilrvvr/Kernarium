# SPDX-License-Identifier: GPL-2.0-or-later
"""The code of the service-discovery probe application, assembled by hand into a DEX file.

The host has no Android SDK; property_probe_dex.py's assembler and tables and
webview_renderer_dex.py's writer do the work and this module lays out an activity and the listener
it resolves with. The Java they stand for:

    public class Finder extends Activity implements NsdManager.DiscoveryListener {
        public void onCreate(Bundle state) {
            super.onCreate(state);
            NsdManager nsd = (NsdManager) getSystemService("servicediscovery");
            Log.i(TAG, "search");
            nsd.discoverServices(getIntent().getStringExtra("type"), 1, this);   // PROTOCOL_DNS_SD
        }
        public void onServiceFound(NsdServiceInfo info) {
            if (info.getServiceName().equals(getIntent().getStringExtra("name"))) {
                Log.i(TAG, "found");
                ((NsdManager) getSystemService("servicediscovery"))
                        .resolveService(info, new Resolver());
            } else {
                Log.i(TAG, "found another");
            }
        }
        public void onServiceLost(NsdServiceInfo info) {
            if (info.getServiceName().equals(getIntent().getStringExtra("name"))) Log.i(TAG, "lost");
        }
        public void onStartDiscoveryFailed(String type, int code) {
            Log.i(TAG, "start failed");
            Log.i(TAG, String.valueOf(code));
        }
        public void onDiscoveryStarted(String type) { Log.i(TAG, "started"); }
        public void onDiscoveryStopped(String type) { Log.i(TAG, "stopped"); }
        public void onStopDiscoveryFailed(String type, int code) {}
    }

    // NsdManager refuses one object registered twice, so the activity cannot also resolve.
    public class Resolver implements NsdManager.ResolveListener {
        public void onServiceResolved(NsdServiceInfo info) {
            Log.i(TAG, "resolved");
            Log.i(TAG, String.valueOf(info.getPort()));
            if (info.getHost() != null) Log.i(TAG, "address");
        }
        public void onResolveFailed(NsdServiceInfo info, int code) {
            Log.i(TAG, "resolve failed");
            Log.i(TAG, String.valueOf(code));
        }
    }

The log holds only these words, a port and an error number: never the name of a service or an address.
"""

from __future__ import annotations

import sys

sys.dont_write_bytecode = True

import property_probe_dex as base  # noqa: E402
import webview_renderer_dex as writer  # noqa: E402

CLASS_NAME = "org.example.andarium.nsdprobe.Finder"
RESOLVER_NAME = "org.example.andarium.nsdprobe.Resolver"
TAG = "NsdProbe"
#: What the activity reads from the intent that starts it.
TYPE_EXTRA = "type"
NAME_EXTRA = "name"

ACTIVITY = "Landroid/app/Activity;"
BUNDLE = "Landroid/os/Bundle;"
LOG = "Landroid/util/Log;"
SERVICE = "servicediscovery"
MANAGER = "Landroid/net/nsd/NsdManager;"
INFO = "Landroid/net/nsd/NsdServiceInfo;"
DISCOVERY_LISTENER = "Landroid/net/nsd/NsdManager$DiscoveryListener;"
RESOLVE_LISTENER = "Landroid/net/nsd/NsdManager$ResolveListener;"
INET_ADDRESS = "Ljava/net/InetAddress;"


def build_dex() -> bytes:
    """The DEX file with the two classes."""
    pools = base.Pools()
    finder = writer.DexClass(
        pools.type(base.descriptor(CLASS_NAME)),
        pools.type(ACTIVITY),
        (pools.type(DISCOVERY_LISTENER),),
    )
    resolver = writer.DexClass(
        pools.type(base.descriptor(RESOLVER_NAME)),
        pools.type(base.OBJECT),
        (pools.type(RESOLVE_LISTENER),),
    )
    owner = finder.descriptor

    init = pools.method(owner, "<init>", "V")
    activity_init = pools.method(ACTIVITY, "<init>", "V")
    resolver_init = pools.method(resolver.descriptor, "<init>", "V")
    object_init = pools.method(base.OBJECT, "<init>", "V")
    on_create = pools.method(owner, "onCreate", "V", (BUNDLE,))
    activity_on_create = pools.method(ACTIVITY, "onCreate", "V", (BUNDLE,))
    get_service = pools.method(ACTIVITY, "getSystemService", base.OBJECT, (base.STRING,))
    get_intent = pools.method(ACTIVITY, "getIntent", base.INTENT)
    get_extra = pools.method(base.INTENT, "getStringExtra", base.STRING, (base.STRING,))
    discover = pools.method(
        MANAGER, "discoverServices", "V", (base.STRING, "I", DISCOVERY_LISTENER)
    )
    resolve = pools.method(MANAGER, "resolveService", "V", (INFO, RESOLVE_LISTENER))
    service_name = pools.method(INFO, "getServiceName", base.STRING)
    port = pools.method(INFO, "getPort", "I")
    host = pools.method(INFO, "getHost", INET_ADDRESS)
    equals = pools.method(base.STRING, "equals", "Z", (base.OBJECT,))
    value_of = pools.method(base.STRING, "valueOf", base.STRING, ("I",))
    log = pools.method(LOG, "i", "I", (base.STRING, base.STRING))

    listener = {
        "onServiceFound": pools.method(owner, "onServiceFound", "V", (INFO,)),
        "onServiceLost": pools.method(owner, "onServiceLost", "V", (INFO,)),
        "onStartDiscoveryFailed": pools.method(
            owner, "onStartDiscoveryFailed", "V", (base.STRING, "I")
        ),
        "onStopDiscoveryFailed": pools.method(
            owner, "onStopDiscoveryFailed", "V", (base.STRING, "I")
        ),
        "onDiscoveryStarted": pools.method(owner, "onDiscoveryStarted", "V", (base.STRING,)),
        "onDiscoveryStopped": pools.method(owner, "onDiscoveryStopped", "V", (base.STRING,)),
    }
    answers = {
        name: pools.method(resolver.descriptor, name, "V", parameters)
        for name, parameters in (
            ("onServiceResolved", (INFO,)),
            ("onResolveFailed", (INFO, "I")),
        )
    }
    for text in (
        TAG,
        TYPE_EXTRA,
        NAME_EXTRA,
        SERVICE,
        "search",
        "found",
        "found another",
        "lost",
        "resolved",
        "address",
        "resolve failed",
        "start failed",
        "started",
        "stopped",
    ):
        pools.string(text)

    def say(body: base.Code, tag: int, message: int, text: str) -> None:
        body.op("const-string", tag, TAG)
        body.op("const-string", message, text)
        body.op("invoke-static", log, tag, message)

    def say_number(body: base.Code, tag: int, message: int, number: int) -> None:
        """`number` is the register that holds the int; `message` may be it."""
        body.op("invoke-static", value_of, number)
        body.op("move-result-object", message)
        body.op("const-string", tag, TAG)
        body.op("invoke-static", log, tag, message)

    constructor = base.Code(registers=1, ins=1, outs=1)
    constructor.op("invoke-direct", activity_init, 0)
    constructor.op("return-void")

    # v0 the manager, v1 and v2 temporaries; v3 this, v4 the saved state.
    create = base.Code(registers=5, ins=2, outs=4)
    create.op("invoke-super", activity_on_create, 3, 4)
    create.op("const-string", 1, SERVICE)
    create.op("invoke-virtual", get_service, 3, 1)
    create.op("move-result-object", 0)
    create.op("check-cast", 0, MANAGER)
    say(create, 1, 2, "search")
    create.op("invoke-virtual", get_intent, 3)
    create.op("move-result-object", 2)
    create.op("const-string", 1, TYPE_EXTRA)
    create.op("invoke-virtual", get_extra, 2, 1)
    create.op("move-result-object", 1)
    create.op("const/4", 2, 1)
    create.op("invoke-virtual", discover, 0, 1, 2, 3)
    create.op("return-void")

    def is_ours(body: base.Code, this: int, info: int, other: str) -> None:
        """Jumps to `other` unless the service is the one the intent names; uses v0 to v2."""
        body.op("invoke-virtual", service_name, info)
        body.op("move-result-object", 0)
        body.op("invoke-virtual", get_intent, this)
        body.op("move-result-object", 1)
        body.op("const-string", 2, NAME_EXTRA)
        body.op("invoke-virtual", get_extra, 1, 2)
        body.op("move-result-object", 1)
        body.op("invoke-virtual", equals, 0, 1)
        body.op("move-result", 0)
        body.op("if-eqz", 0, other)

    # v0 to v2 temporaries; v3 this, v4 the service.
    found = base.Code(registers=5, ins=2, outs=3)
    is_ours(found, 3, 4, "other")
    say(found, 0, 1, "found")
    found.op("const-string", 0, SERVICE)
    found.op("invoke-virtual", get_service, 3, 0)
    found.op("move-result-object", 0)
    found.op("check-cast", 0, MANAGER)
    found.op("new-instance", 1, resolver.descriptor)
    found.op("invoke-direct", resolver_init, 1)
    found.op("invoke-virtual", resolve, 0, 4, 1)
    found.op("return-void")
    found.label("other")
    say(found, 0, 1, "found another")
    found.op("return-void")

    lost = base.Code(registers=5, ins=2, outs=2)
    is_ours(lost, 3, 4, "done")
    say(lost, 0, 1, "lost")
    lost.label("done")
    lost.op("return-void")

    # v0 and v1 temporaries; v2 this, v3 the service.
    resolved = base.Code(registers=4, ins=2, outs=2)
    say(resolved, 0, 1, "resolved")
    resolved.op("invoke-virtual", port, 3)
    resolved.op("move-result", 1)
    say_number(resolved, 0, 1, 1)
    resolved.op("invoke-virtual", host, 3)
    resolved.op("move-result-object", 0)
    resolved.op("if-eqz", 0, "done")
    say(resolved, 0, 1, "address")
    resolved.label("done")
    resolved.op("return-void")

    # v0 and v1 temporaries; v2 this, v3 the service or the type, v4 the error.
    def failed(text: str) -> base.Code:
        body = base.Code(registers=5, ins=3, outs=2)
        say(body, 0, 1, text)
        say_number(body, 0, 1, 4)
        body.op("return-void")
        return body

    def told(text: str) -> base.Code:
        # v0 and v1 temporaries; v2 this, v3 the type.
        body = base.Code(registers=4, ins=2, outs=2)
        say(body, 0, 1, text)
        body.op("return-void")
        return body

    resolver_constructor = base.Code(registers=1, ins=1, outs=1)
    resolver_constructor.op("invoke-direct", object_init, 0)
    resolver_constructor.op("return-void")

    stop_failed = base.Code(registers=3, ins=3, outs=0)
    stop_failed.op("return-void")

    finder.add(init, base.ACC_PUBLIC | base.ACC_CONSTRUCTOR, constructor, direct=True)
    finder.add(on_create, base.ACC_PUBLIC, create)
    for name, body in (
        ("onServiceFound", found),
        ("onServiceLost", lost),
        ("onStartDiscoveryFailed", failed("start failed")),
        ("onStopDiscoveryFailed", stop_failed),
        ("onDiscoveryStarted", told("started")),
        ("onDiscoveryStopped", told("stopped")),
    ):
        finder.add(listener[name], base.ACC_PUBLIC, body)
    resolver.add(
        resolver_init, base.ACC_PUBLIC | base.ACC_CONSTRUCTOR, resolver_constructor, direct=True
    )
    resolver.add(answers["onServiceResolved"], base.ACC_PUBLIC, resolved)
    resolver.add(answers["onResolveFailed"], base.ACC_PUBLIC, failed("resolve failed"))
    return writer.write_dex(pools, [finder, resolver])
