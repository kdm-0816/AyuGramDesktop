#pragma once

#include "ui/widgets/menu/menu_add_action_callback.h"

class DocumentData;
class HistoryItem;

namespace ChatHelpers {
class Show;
} // namespace ChatHelpers

namespace AyuExternalShare {

void AddAction(
	const Ui::Menu::MenuCallback &addAction,
	const std::shared_ptr<ChatHelpers::Show> &show,
	not_null<HistoryItem*> item,
	DocumentData *expected,
	const style::icon *icon,
	Fn<bool()> stillCurrent = nullptr);

} // namespace AyuExternalShare
