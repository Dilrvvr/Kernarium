// SPDX-License-Identifier: GPL-2.0-or-later
#include "shared_mutex_contract.hpp"
#include "word_shared_mutex.hpp"

int main()
{
	using namespace uml::testing::shared_mutex_contract;
	using uml::memory::WordSharedMutex;
	constexpr const char *lock = "word shared mutex";
	const bool passed =
		writers_exclude_readers_and_each_other<WordSharedMutex>(lock) &&
		readers_hold_the_lock_together<WordSharedMutex>(lock) &&
		a_waiting_writer_is_not_starved<WordSharedMutex>(lock);
	return passed ? 0 : 1;
}
