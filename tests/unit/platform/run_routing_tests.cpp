// SPDX-License-Identifier: GPL-2.0-or-later
#include "allocation_failure.hpp"
#include "require.hpp"
#include "run_routing.hpp"
#include "run_routing_testing.hpp"

#include <cstdio>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <thread>

namespace {

using uml::testing::require;

template<typename Action>
uml::routing::Route resolve_during_transaction(
	uml::routing::testing::TransactionBoundary boundary,
	Action &&action, const char *timeout_message)
{
	uml::routing::Route resolution;
	bool paused{};
	uml::routing::testing::pause_next_transaction(boundary);
	std::thread resolver{[&] {
		paused = uml::routing::testing::wait_for_transaction_pause(5000);
		if (paused)
			resolution = uml::routing::current_route();
		else
			uml::routing::testing::cancel_transaction_pause();
	}};
	action();
	resolver.join();
	require(paused, timeout_message);
	return resolution;
}

void require_route(const uml::routing::Route &route, void *runtime,
	void *network, const char *message)
{
	require(route.runtime == runtime && route.network == network, message);
}

void test_publication_and_retirement_are_one_observable_transaction()
{
	int runtime_a;
	int network_a;
	int runtime_b;
	int network_b;

	std::optional<uml::routing::ActiveRouteScope> route_a;
	const auto during_a_commit = resolve_during_transaction(
		uml::routing::testing::TransactionBoundary::commit,
		[&] { route_a.emplace(&runtime_a, &network_a); },
		"route commit did not reach its deterministic boundary");
	require_route(during_a_commit, &runtime_a, &network_a,
		"commit exposed a partial runtime/network route");
	require_route(uml::routing::current_route(), &runtime_a, &network_a,
		"bound thread did not observe both published endpoints");

	const auto during_a_retirement = resolve_during_transaction(
		uml::routing::testing::TransactionBoundary::retirement,
		[&] { route_a.reset(); },
		"route retirement did not reach its deterministic boundary");
	require_route(during_a_retirement, nullptr, nullptr,
		"retirement exposed a partial or active route");
	require_route(uml::routing::current_route(), nullptr, nullptr,
		"bound thread retained retired route");

	std::optional<uml::routing::ActiveRouteScope> route_b;
	const auto during_b_commit = resolve_during_transaction(
		uml::routing::testing::TransactionBoundary::commit,
		[&] { route_b.emplace(&runtime_b, &network_b); },
		"second route commit did not reach its deterministic boundary");
	require_route(during_b_commit, &runtime_b, &network_b,
		"second route did not publish both endpoints coherently");

	const auto during_b_retirement = resolve_during_transaction(
		uml::routing::testing::TransactionBoundary::retirement,
		[&] { route_b.reset(); },
		"second route retirement did not reach its deterministic boundary");
	require_route(during_b_retirement, nullptr, nullptr,
		"second route retirement exposed a partial or active route");
}

void test_publication_and_retirement_are_allocation_free()
{
	int runtime_a;
	int network_a;

	uml::testing::fail_next_allocation();
	{
		uml::routing::ActiveRouteScope route_a{&runtime_a, &network_a};
		require_route(uml::routing::current_route(),
			&runtime_a, &network_a,
			"active route did not bind both endpoints");
	}
	require_route(uml::routing::current_route(), nullptr, nullptr,
		"retired route did not clear both endpoints");
	require(uml::testing::cancel_pending_allocation_failure(),
		"route publication or retirement allocated");
}

} // namespace

int main()
{
	try {
		test_publication_and_retirement_are_one_observable_transaction();
		test_publication_and_retirement_are_allocation_free();
		return EXIT_SUCCESS;
	} catch (const std::exception &error) {
		std::fprintf(stderr, "run routing test failed: %s\n", error.what());
		return EXIT_FAILURE;
	}
}
