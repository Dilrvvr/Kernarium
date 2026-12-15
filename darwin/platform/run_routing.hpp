// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace uml::routing {

/* Runtime and device state remain owned by their respective modules.  The
 * routing layer carries only opaque endpoints so both modules can resolve one
 * coherent run identity without depending on each other. */
struct Route final {
	void *runtime{};
	void *network{};
};

class ActiveRouteScope final {
public:
	/* Publication and retirement are intrusive and allocation-free. */
	ActiveRouteScope(void *runtime, void *network) noexcept;
	~ActiveRouteScope();

	ActiveRouteScope(const ActiveRouteScope &) = delete;
	ActiveRouteScope &operator=(const ActiveRouteScope &) = delete;

private:
	friend Route current_route() noexcept;

	Route route_;
};

/* A bound entry thread resolves its own route; an unbound kernel or carrier
 * thread resolves the published active run's route. Process admission admits
 * at most one active run at a time; empty endpoints mean no run is active and
 * the caller must fail closed. */
[[nodiscard]] Route current_route() noexcept;

} // namespace uml::routing
