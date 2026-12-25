// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <exception>

namespace uml::device {

/*
 * Ends a launch that an exception leaves.
 *
 * A launch ends by `finish()` and then by _Exit(), which runs no destructor.
 * An exception that leaves the function that owns the launch skips both, and
 * unwinds the launch in member order instead: services and the GPU stop
 * without the settling `finish()` does (the autorelease pool, the encoder's
 * capability discovery). Declared after the launch, this ends it first. It
 * does nothing when the scope is left without an exception: the normal exit
 * is the launch's own.
 */
template<typename Launch> class EndOnUnwind final {
public:
	explicit EndOnUnwind(Launch &launch) noexcept : launch_(launch) {}
	~EndOnUnwind()
	{
		if (std::uncaught_exceptions() > exceptions_)
			launch_.finish();
	}

	EndOnUnwind(const EndOnUnwind &) = delete;
	EndOnUnwind &operator=(const EndOnUnwind &) = delete;

private:
	Launch &launch_;
	const int exceptions_ = std::uncaught_exceptions();
};

} // namespace uml::device
