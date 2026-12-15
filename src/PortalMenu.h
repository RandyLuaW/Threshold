#pragma once

#include "MenuSettings.h"

namespace Portal::Menu
{
	using Job = void (*)();
	using Enqueue = bool (*)(Job);
	void Register(Enqueue enqueue, const Status& initial);
	void Reset();
	bool Update(const Status& status);
	bool Registered() noexcept;
}
