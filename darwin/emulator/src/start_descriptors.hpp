// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "platform/descriptor.hpp"
#include "uml/emulator.h"

#include <string>
#include <string_view>
#include <vector>

namespace uml::emulator {

/* The launcher owns these endpoints while it constructs and validates one
 * attempt. Only descriptors carried here are transferred by the run. */
class StartDescriptors final {
public:
	StartDescriptors() = default;
	StartDescriptors(StartDescriptors &&) noexcept = default;
	StartDescriptors &operator=(StartDescriptors &&) noexcept = default;
	StartDescriptors(const StartDescriptors &) = delete;
	StartDescriptors &operator=(const StartDescriptors &) = delete;

	void add(platform::UniqueDescriptor descriptor)
	{
		descriptors_.push_back(std::move(descriptor));
	}

	void append(std::vector<std::string> &arguments,
		std::string_view prefix, platform::UniqueDescriptor descriptor,
		std::string_view suffix = {})
	{
		std::string argument{prefix};
		argument += std::to_string(descriptor.get());
		argument += suffix;
		add(std::move(descriptor));
		arguments.push_back(std::move(argument));
	}

	void append_virtio(std::vector<std::string> &arguments,
		platform::UniqueDescriptor descriptor, std::uint32_t device_id)
	{
		append(arguments, "virtio_uml.device=fd=", std::move(descriptor),
			":" + std::to_string(device_id));
	}

	void release_to_kernel() noexcept
	{
		for (auto &descriptor : descriptors_)
			(void)descriptor.release();
	}

private:
	std::vector<platform::UniqueDescriptor> descriptors_;
};

/* Consumes the attempt's endpoints even when admission or loading fails. */
int run_with_descriptors(uml_emulator *emulator, int argc,
	const char *const argv[], const char *const envp[],
	StartDescriptors descriptors) noexcept;

} // namespace uml::emulator
