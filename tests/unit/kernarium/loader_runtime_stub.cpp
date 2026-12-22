// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * A dynamic library that stands in for a runtime the loader has to refuse
 * (kernarium-loader-load-failure): without KERNARIUM_STUB_ENTRY it exports no
 * entry point, and with it one that hands out no table.
 */
#ifdef KERNARIUM_STUB_ENTRY
extern "C" const void* kernarium_runtime_get_api_v28()
{
    return nullptr;
}
#else
extern "C" void kernarium_runtime_stub()
{
}
#endif
