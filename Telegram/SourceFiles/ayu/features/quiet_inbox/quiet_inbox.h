#pragma once

#include "ayu/features/quiet_inbox/quiet_inbox_rules.h"
#include "base/flat_map.h"
#include "dialogs/dialogs_common.h"
#include "dialogs/dialogs_key.h"
#include "mtproto/sender.h"

class History;
class HistoryItem;

namespace Data {
class Folder;
} // namespace Data

namespace Main {
class Session;
} // namespace Main

namespace AyuQuietInbox {

class Controller final {
public:
	explicit Controller(not_null<Main::Session*> session);

	[[nodiscard]] bool enabled() const;
	[[nodiscard]] rpl::producer<bool> enabledValue() const;
	void setEnabled(bool enabled);

	void checkNewMessage(not_null<HistoryItem*> item);
	void checkDialog(
		not_null<History*> history,
		Data::Folder *folder,
		MsgId topMessageId);
	[[nodiscard]] bool acceptSettings(
		PeerId peerId,
		const MTPPeerNotifySettings &settings);
	void settingsEdited(PeerId peerId);
	void folderEdited(PeerId peerId);
	void folderChanged(not_null<History*> history, bool wasArchived);

	[[nodiscard]] bool holding(PeerId peerId) const;
	[[nodiscard]] bool holdNotification(not_null<HistoryItem*> item);

	[[nodiscard]] bool archiveNeeded() const;
	[[nodiscard]] Dialogs::UnreadState visibleUnread(
		const Dialogs::UnreadState &total,
		Dialogs::Key except = {}) const;
	[[nodiscard]] Dialogs::UnreadState visibleInFilter(FilterId filterId) const;
	[[nodiscard]] rpl::producer<> visibilityChanges() const;

private:
	struct Held {
		std::vector<FullMsgId> notifications;
		mtpRequestId checkRequest = 0;
		MsgId oldest = 0;
		MsgId newest = 0;
		bool dialogSeen = false;
		bool entryReady = false;
		bool messagesReady = false;
		bool fresh = false;
		bool interacted = false;
		bool overridden = false;
		bool localEdit = false;
		bool folderEdited = false;
		bool applyingFolder = false;
		bool pending = false;
		bool writing = false;
		bool undoing = false;
		bool cancelled = false;
	};

	void load();
	void save();
	void store(PeerId peerId, Record record);
	[[nodiscard]] std::optional<Record> lookup(PeerId peerId) const;

	[[nodiscard]] bool mayStartThread(not_null<HistoryItem*> item) const;
	void hold(not_null<History*> history, bool fromDialog = false);
	void requestMessages(not_null<History*> history, MsgId offsetId);
	void applyMessages(
		not_null<History*> history,
		const MTPmessages_Messages &result);
	void decide(not_null<History*> history);
	[[nodiscard]] bool canFilter(not_null<History*> history, const Held &held);
	void mute(not_null<History*> history);
	void afterMute(not_null<History*> history, bool accepted);
	void editArchive(not_null<History*> history, bool archive);
	void archived(not_null<History*> history, bool dispatched);
	void undoMute(not_null<History*> history);
	void finish(not_null<History*> history, State state);
	void unresolved(not_null<History*> history);
	void release(not_null<History*> history, bool notify = true);
	void show(not_null<History*> history, const std::vector<FullMsgId> &ids);

	void loadArchive();
	[[nodiscard]] bool hidesUnread(History *history) const;
	[[nodiscard]] Dialogs::UnreadState hiddenUnread(FilterId filterId) const;

	const not_null<Main::Session*> _session;
	const std::string _prefKey;

	MTP::Sender _api;
	rpl::variable<TimeId> _since = 0;
	rpl::event_stream<> _visibilityChanges;
	base::flat_map<PeerId, Record> _records;
	base::flat_map<PeerId, Held> _held;

};

} // namespace AyuQuietInbox
