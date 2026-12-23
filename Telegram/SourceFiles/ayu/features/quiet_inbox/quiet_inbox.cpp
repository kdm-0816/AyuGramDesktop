#include "ayu/features/quiet_inbox/quiet_inbox.h"

#include "apiwrap.h"
#include "base/unixtime.h"
#include "core/application.h"
#include "core/core_settings.h"
#include "data/data_chat_filters.h"
#include "data/data_folder.h"
#include "data/data_histories.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "data/notify/data_notify_settings.h"
#include "history/history.h"
#include "history/history_item.h"
#include "main/main_session.h"
#include "window/notifications_manager.h"

namespace AyuQuietInbox {
namespace {

constexpr auto kMessagesPerPage = 100;

[[nodiscard]] bool IsServiceEvent(not_null<HistoryItem*> item) {
	const auto media = item->media();
	return ServiceEvent(item->isService(), media && media->call());
}

[[nodiscard]] bool Eligible(not_null<PeerData*> peer, bool service = false) {
	const auto user = peer->asUser();
	return user
		&& !user->isSelf()
		&& !user->isContact()
		&& !user->isBot()
		&& !user->isSupport()
		&& !user->isRepliesChat()
		&& !user->isServiceUser()
		&& CanStart(peerToUser(peer->id).bare, service);
}

[[nodiscard]] MTPPeerNotifySettings PeerSettings(bool mute) {
	using Flag = MTPDpeerNotifySettings::Flag;
	return MTP_peerNotifySettings(
		MTP_flags(mute ? Flag::f_mute_until : Flag(0)),
		MTPBool(),
		MTPBool(),
		MTP_int(Data::MuteValue{ .forever = mute }.until()),
		MTPNotificationSound(),
		MTPNotificationSound(),
		MTPNotificationSound(),
		MTPBool(),
		MTPBool(),
		MTPNotificationSound(),
		MTPNotificationSound(),
		MTPNotificationSound());
}

[[nodiscard]] bool IsHistoryCleared(const MTPMessage &message) {
	return (message.type() == mtpc_messageService)
		&& (message.c_messageService().vaction().type()
			== mtpc_messageActionHistoryClear);
}

} // namespace

Controller::Controller(not_null<Main::Session*> session)
: _session(session)
, _prefKey("quiet_inbox_" + std::to_string(session->uniqueId()))
, _api(&session->mtp()) {
	load();
}

void Controller::load() {
	const auto serialized = Core::App().settings().readPref<QByteArray>(
		_prefKey);
	if (serialized.isEmpty()) {
		return;
	}
	auto stream = QDataStream(serialized);
	stream.setVersion(QDataStream::Qt_5_1);

	auto since = qint32();
	auto count = qint32();
	stream >> since >> count;
	auto records = base::flat_map<PeerId, Record>();
	for (auto i = 0; i < count; ++i) {
		auto peerId = quint64();
		auto till = qint64();
		auto state = qint32();
		stream >> peerId >> till >> state;
		if (stream.status() != QDataStream::Ok
			|| state < qint32(State::Kept)
			|| state > qint32(State::Unverified)) {
			LOG(("App Error: Bad quiet inbox data."));
			return;
		}
		records.emplace(
			DeserializePeerId(peerId),
			Record{ .till = till, .state = State(state) });
	}
	_since = since;
	_records = std::move(records);
}

void Controller::save() {
	auto serialized = QByteArray();
	{
		auto stream = QDataStream(&serialized, QIODevice::WriteOnly);
		stream.setVersion(QDataStream::Qt_5_1);
		stream << qint32(_since.current()) << qint32(_records.size());
		for (const auto &[peerId, record] : _records) {
			stream
				<< SerializePeerId(peerId)
				<< qint64(record.till)
				<< qint32(record.state);
		}
	}
	Core::App().settings().writePref<QByteArray>(_prefKey, serialized);
}

void Controller::store(PeerId peerId, Record record) {
	const auto previous = lookup(peerId);
	_records[peerId] = record;
	save();
	if (PendingWrite(record.state)
		|| (previous && PendingWrite(previous->state))) {
		Core::App().saveSettings();
	}
	_visibilityChanges.fire({});
}

void Controller::folderChanged(not_null<History*> history, bool wasArchived) {
	const auto id = history->peer->id;
	const auto restored = wasArchived && !history->folder();
	const auto i = _held.find(id);
	if (i != end(_held)) {
		auto &held = i->second;
		if (held.applyingFolder) {
			return;
		}
		held.folderEdited |= held.writing;
		held.interacted |= restored;
	}
	const auto record = lookup(id);
	if (!record || record->state == State::Kept) {
		return;
	}
	if (restored) {
		folderEdited(id);
	} else if (history->folder()
		&& i != end(_held)
		&& i->second.folderEdited
		&& OwnsArchive(record->state)) {
		store(id, {
			.till = record->till,
			.state = ExternalArchive(record->state),
		});
	} else if (history->folder()) {
		_visibilityChanges.fire({});
	}
	_session->data().notifyUnreadBadgeChanged();
}

std::optional<Record> Controller::lookup(PeerId peerId) const {
	const auto i = _records.find(peerId);
	return (i != end(_records)) ? i->second : std::optional<Record>();
}

bool Controller::enabled() const {
	return (_since.current() != 0);
}

rpl::producer<bool> Controller::enabledValue() const {
	return _since.value() | rpl::map([](TimeId since) {
		return (since != 0);
	});
}

void Controller::setEnabled(bool enabled) {
	if (this->enabled() == enabled) {
		return;
	}
	_since = enabled ? base::unixtime::now() : TimeId();
	auto persist = false;
	if (!enabled) {
		for (auto &[id, record] : _records) {
			if (record.state == State::Archiving) {
				record.state = State::RestoreBoth;
				persist = true;
			} else if (record.state == State::Pending) {
				record.state = State::RestoreMute;
				persist = true;
			}
		}
		auto cancel = std::vector<PeerId>();
		for (const auto &[id, held] : _held) {
			cancel.push_back(id);
		}
		for (const auto id : cancel) {
			const auto history = _session->data().history(id);
			auto &held = _held[id];
			if (held.writing || held.pending) {
				held.cancelled = true;
				show(history, {});
			} else {
				release(history);
			}
		}
	}
	save();
	if (persist) {
		Core::App().saveSettings();
	}
	loadArchive();
	_visibilityChanges.fire({});
	_session->data().notifyUnreadBadgeChanged();
}

bool Controller::mayStartThread(not_null<HistoryItem*> item) const {
	const auto history = item->history();
	return enabled()
		&& item->isRegular()
		&& !item->out()
		&& (item->date() >= _since.current())
		&& !_held.contains(history->peer->id)
		&& Eligible(history->peer, IsServiceEvent(item));
}

void Controller::checkNewMessage(not_null<HistoryItem*> item) {
	const auto history = item->history();
	const auto id = history->peer->id;
	const auto record = lookup(id);
	if (item->out()) {
		if (const auto i = _held.find(id); i != end(_held)) {
			i->second.interacted = true;
		}
	} else if ((!history->inChatList() || Recoverable(record))
		&& mayStartThread(item)
		&& NeedsCheck(record, item->id.bare, history->folder() != nullptr)) {
		hold(history);
	}
}

void Controller::checkDialog(
		not_null<History*> history,
		Data::Folder *folder,
		MsgId topMessageId) {
	const auto peerId = history->peer->id;
	if (const auto i = _held.find(peerId); i != end(_held)) {
		i->second.dialogSeen = true;
		return;
	}
	const auto record = lookup(peerId);
	if (record && PendingWrite(record->state)) {
		hold(history, true);
		return;
	} else if (!enabled()
		|| (history->inChatList() && !folder && !Recoverable(record))) {
		return;
	}
	const auto item = _session->data().message(peerId, topMessageId);
	if (item
		&& mayStartThread(item)
		&& NeedsCheck(record, topMessageId.bare, folder != nullptr)) {
		hold(history, true);
	}
}

void Controller::settingsEdited(PeerId peerId) {
	if (const auto i = _held.find(peerId); i != end(_held)) {
		auto &held = i->second;
		held.localEdit = true;
		held.overridden = true;
		held.interacted = true;
	}
	if (const auto record = lookup(peerId); Recoverable(record)) {
		const auto state = OwnsArchive(record->state)
			? State::RestoreFolder
			: State::Kept;
		store(peerId, { .till = record->till, .state = state });
	}
}

void Controller::folderEdited(PeerId peerId) {
	if (const auto i = _held.find(peerId); i != end(_held)) {
		i->second.folderEdited = true;
		i->second.interacted = true;
	}
	if (const auto record = lookup(peerId)) {
		const auto state = (PendingWrite(record->state)
				&& record->state != State::RestoreFolder)
			? State::RestoreMute
			: State::Kept;
		store(peerId, { .till = record->till, .state = state });
	}
}

bool Controller::acceptSettings(
		PeerId peerId,
		const MTPPeerNotifySettings &settings) {
	const auto i = _held.find(peerId);
	if (i == end(_held)) {
		return true;
	}
	auto &held = i->second;
	if (held.localEdit) {
		return false;
	}
	const auto &data = settings.data();
	const auto ownMute = (held.writing || held.pending)
		&& (data.vflags().v == MTPDpeerNotifySettings::Flag::f_mute_until)
		&& (data.vmute_until().value_or_empty()
			== Data::MuteValue{ .forever = true }.until());
	if (ownMute || (held.undoing && !data.vflags().v)) {
		return !held.overridden;
	}
	held.overridden |= held.writing || bool(data.vflags().v);
	return true;
}

bool Controller::holding(PeerId peerId) const {
	const auto i = _held.find(peerId);
	return i != end(_held) && !i->second.cancelled;
}

bool Controller::holdNotification(not_null<HistoryItem*> item) {
	const auto i = _held.find(item->history()->peer->id);
	if (i == end(_held)
		|| i->second.cancelled
		|| item->out()
		|| IsServiceEvent(item)) {
		return false;
	}
	i->second.notifications.push_back(item->fullId());
	return true;
}

void Controller::hold(not_null<History*> history, bool fromDialog) {
	const auto peerId = history->peer->id;
	const auto record = lookup(peerId);
	_held.emplace(peerId, Held{
		.dialogSeen = fromDialog,
		.pending = record && PendingWrite(record->state),
		.cancelled = !enabled() || (record && Restoring(record->state)),
	});
	requestMessages(history, 0);
	_session->data().histories().requestDialogEntry(history, [=] {
		const auto i = _held.find(peerId);
		if (i == end(_held) || i->second.entryReady) {
			return;
		} else if (!i->second.dialogSeen) {
			unresolved(history);
			return;
		}
		i->second.entryReady = true;
		decide(history);
	});
}

void Controller::requestMessages(
		not_null<History*> history,
		MsgId offsetId) {
	const auto peerId = history->peer->id;
	_held[peerId].checkRequest = _api.request(MTPmessages_GetHistory(
		history->peer->input(),
		MTP_int(offsetId),
		MTP_int(0),
		MTP_int(0),
		MTP_int(kMessagesPerPage),
		MTP_int(0),
		MTP_int(0),
		MTP_long(0)
	)).done([=](const MTPmessages_Messages &result) {
		applyMessages(history, result);
	}).fail([=] {
		_held[peerId].checkRequest = 0;
		unresolved(history);
	}).handleFloodErrors().send();
}

void Controller::applyMessages(
		not_null<History*> history,
		const MTPmessages_Messages &result) {
	const auto peerId = history->peer->id;
	const auto i = _held.find(peerId);
	if (i == end(_held)) {
		return;
	}
	auto &held = i->second;
	held.checkRequest = 0;
	const auto record = lookup(peerId);
	auto oldest = MsgId();
	auto existing = false;
	result.match([](const MTPDmessages_messagesNotModified &) {
	}, [&](const auto &data) {
		for (const auto &message : data.vmessages().v) {
			const auto id = IdFromMessage(message);
			oldest = oldest ? std::min(oldest, id) : id;
			if (message.type() == mtpc_messageEmpty) {
				continue;
			} else if (message.type() == mtpc_message) {
				held.oldest = held.oldest ? std::min(held.oldest, id) : id;
				held.newest = std::max(held.newest, id);
			}
			existing = existing || ProvesExisting({
				.id = id.bare,
				.date = DateFromMessage(message),
				.out = bool(FlagsFromMessage(message)
					& MTPDmessage::Flag::f_out),
				.historyCleared = IsHistoryCleared(message),
			}, _since.current(), record);
		}
	});
	if (!existing
		&& oldest
		&& (result.type() != mtpc_messages_messages)) {
		requestMessages(history, oldest);
		return;
	}
	held.fresh = !existing;
	held.messagesReady = true;
	decide(history);
}

void Controller::decide(not_null<History*> history) {
	const auto peer = history->peer;
	const auto i = _held.find(peer->id);
	if (i == end(_held)
		|| !i->second.entryReady
		|| !i->second.messagesReady) {
		return;
	}
	auto &held = i->second;
	if (!held.pending && (!enabled() || !Eligible(peer))) {
		release(history);
		return;
	} else if (!held.newest
		|| !history->folderKnown()
		|| peer->notify().settingsUnknown()) {
		unresolved(history);
		return;
	}
	const auto until = peer->notify().muteUntil();
	const auto record = lookup(peer->id);
	const auto muted = until && *until > base::unixtime::now();
	const auto action = Choose({
		.fresh = held.fresh,
		.interacted = !canFilter(history, held),
		.archived = (history->folder() != nullptr),
		.muted = muted,
		.hasOverrides = held.overridden || (!held.pending && until.has_value()),
	}, record);
	switch (action) {
	case Action::Nothing: release(history); break;
	case Action::Keep: finish(history, State::Kept); break;
	case Action::RememberMuted: finish(history, State::Muted); break;
	case Action::MarkFiltered: finish(history, State::Filtered); break;
	case Action::Filter: mute(history); break;
	case Action::ResumeArchive:
		held.writing = true;
		afterMute(history, true);
		break;
	case Action::UndoArchive:
		held.writing = true;
		held.overridden |= !muted || record->state == State::RestoreFolder;
		editArchive(history, false);
		break;
	case Action::UndoMute:
		held.writing = true;
		undoMute(history);
		break;
	}
}

bool Controller::canFilter(not_null<History*> history, const Held &held) {
	const auto last = history->lastMessage();
	return enabled()
		&& !held.cancelled
		&& !held.interacted
		&& last
		&& !last->out()
		&& history->inboxReadTillId() < held.oldest
		&& Eligible(history->peer)
		&& history->peer->asUser()->contactStatus()
			== UserData::ContactStatus::NotContact;
}

void Controller::mute(not_null<History*> history) {
	const auto peer = history->peer;
	auto &held = _held[peer->id];
	held.writing = true;
	store(peer->id, { .till = held.oldest.bare, .state = State::Pending });
	auto settings = Data::PeerNotifySettings();
	settings.change(PeerSettings(true));
	_api.request(MTPaccount_UpdateNotifySettings(
		MTP_inputNotifyPeer(peer->input()),
		settings.serialize()
	)).done([=](const MTPBool &result) {
		afterMute(history, mtpIsTrue(result));
	}).fail([=] {
		afterMute(history, false);
	}).handleFloodErrors().send();
}

void Controller::afterMute(not_null<History*> history, bool accepted) {
	const auto &held = _held[history->peer->id];
	const auto eligible = canFilter(history, held);
	if (held.overridden
		&& eligible
		&& history->notify().muteUntil().value_or(0) > base::unixtime::now()) {
		finish(history, State::Muted);
		return;
	}
	const auto next = AfterMute(
		accepted,
		eligible,
		held.overridden,
		history->folder() != nullptr);
	switch (next) {
	case Next::Release:
		return finish(history, (eligible && !held.overridden)
			? State::Retry
			: State::Kept);
	case Next::UndoMute: return undoMute(history);
	case Next::Archived: return archived(history, false);
	case Next::Archive: return editArchive(history, true);
	case Next::UndoArchive: Unexpected("Archive not dispatched yet.");
	}
}

void Controller::editArchive(not_null<History*> history, bool archive) {
	const auto id = history->peer->id;
	const auto &held = _held[id];
	const auto state = archive
		? State::Archiving
		: held.overridden ? State::RestoreFolder : State::RestoreBoth;
	store(id, { .till = held.oldest.bare, .state = state });
	_api.request(MTPfolders_EditPeerFolders(
		MTP_vector<MTPInputFolderPeer>(
			1,
			MTP_inputFolderPeer(
				history->peer->input(),
				MTP_int(archive ? Data::Folder::kId : 0)))
	)).done([=](const MTPUpdates &result) {
		_held[id].applyingFolder = true;
		_session->api().applyUpdates(result);
		if (!_held[id].folderEdited) {
			if (archive) {
				history->setFolder(_session->data().folder(Data::Folder::kId));
			} else {
				history->clearFolder();
			}
		}
		_held[id].applyingFolder = false;
		if (archive) {
			archived(history, true);
		} else {
			undoMute(history);
		}
	}).fail([=] {
		if (!archive && history->folder() && !_held[id].folderEdited) {
			release(history, false);
		} else if (archive && history->folder()) {
			archived(history, false);
		} else {
			undoMute(history);
		}
	}).handleFloodErrors().send();
}

void Controller::archived(not_null<History*> history, bool dispatched) {
	const auto peer = history->peer;
	const auto &held = _held[peer->id];
	switch (AfterArchive(
			canFilter(history, held),
			dispatched && !held.folderEdited,
			held.overridden)) {
	case Next::UndoArchive: return editArchive(history, false);
	case Next::UndoMute: return undoMute(history);
	case Next::Release: return finish(history, State::Kept);
	case Next::Archived: break;
	case Next::Archive: Unexpected("Already archived.");
	}
	_session->data().notifySettings().apply(peer, PeerSettings(true));
	finish(history, State::Filtered);
}

void Controller::undoMute(not_null<History*> history) {
	const auto peer = history->peer;
	auto &held = _held[peer->id];
	if (held.overridden) {
		return finish(history, State::Kept);
	}
	held.undoing = true;
	const auto state = canFilter(history, held)
		? State::Pending
		: State::RestoreMute;
	store(peer->id, { .till = held.oldest.bare, .state = state });
	const auto done = [=](bool accepted) {
		const auto &current = _held[peer->id];
		if (current.overridden) {
			finish(history, State::Kept);
		} else if (!accepted) {
			release(history);
		} else {
			const auto retry = canFilter(history, current);
			_session->data().notifySettings().apply(peer, PeerSettings(false));
			finish(history, retry ? State::Retry : State::Kept);
		}
	};
	_api.request(MTPaccount_UpdateNotifySettings(
		MTP_inputNotifyPeer(peer->input()),
		Data::PeerNotifySettings().serialize()
	)).done([=](const MTPBool &result) {
		done(mtpIsTrue(result));
	}).fail([=] {
		done(false);
	}).handleFloodErrors().send();
}

void Controller::finish(not_null<History*> history, State state) {
	const auto peerId = history->peer->id;
	const auto i = _held.find(peerId);
	if (i == end(_held)) {
		return;
	}
	store(peerId, { .till = i->second.newest.bare, .state = state });
	release(history, state == State::Kept);
	loadArchive();
}

void Controller::unresolved(not_null<History*> history) {
	const auto id = history->peer->id;
	const auto record = lookup(id);
	const auto retry = !record || record->state == State::Filtered;
	if (retry && enabled()) {
		store(id, {
			.till = record ? record->till : 0,
			.state = State::Unverified,
		});
	}
	release(history, retry
		|| record->state == State::Unverified
		|| record->state == State::Kept);
}

void Controller::release(not_null<History*> history, bool notify) {
	auto held = _held.take(history->peer->id);
	if (!held) {
		return;
	}
	if (held->checkRequest) {
		_api.request(held->checkRequest).cancel();
	}
	if (!ReplayNotifications(held->writing, notify)) {
		held->notifications.clear();
	}
	show(history, held->notifications);
}

void Controller::show(
		not_null<History*> history,
		const std::vector<FullMsgId> &ids) {
	const auto wasInList = history->inChatList();
	history->updateChatListSortPosition();
	if (!wasInList && history->inChatList() && history->folder()) {
		history->folder()->registerOne(history);
	}
	_session->data().notifyUnreadBadgeChanged();
	for (const auto &id : ids) {
		const auto item = _session->data().message(id);
		if (item && item->showNotification()) {
			const auto notification = Data::ItemNotification{ .item = item };
			item->notificationThread()->pushNotification(notification);
			Core::App().notifications().schedule(notification);
		}
	}
}

bool Controller::archiveNeeded() const {
	return ranges::any_of(_records, [=](const auto &pair) {
		const auto state = pair.second.state;
		return PendingWrite(state)
			|| (enabled() && (state == State::Filtered || state == State::Muted));
	});
}

void Controller::loadArchive() {
	if (!archiveNeeded()) {
		return;
	}
	const auto folder = _session->data().folder(Data::Folder::kId);
	if (!folder->chatsList()->loaded()) {
		_session->api().requestDialogs(folder);
	}
}

bool Controller::hidesUnread(History *history) const {
	if (!history || !enabled()) {
		return false;
	}
	const auto record = lookup(history->peer->id);
	return record && ExcludeUnread(
		record->state,
		history->folder() != nullptr,
		history->inChatList());
}

Dialogs::UnreadState Controller::hiddenUnread(FilterId filterId) const {
	auto result = Dialogs::UnreadState();
	if (!enabled()) {
		return result;
	}
	const auto folder = _session->data().folderLoaded(Data::Folder::kId);
	if (!folder || (!filterId && !folder->inChatList())) {
		return result;
	}
	const auto list = filterId
		? _session->data().chatsFilters().chatsList(filterId)
		: folder->chatsList();
	for (const auto &[peerId, record] : _records) {
		if (record.state == State::Kept) {
			continue;
		}
		const auto history = _session->data().historyLoaded(peerId);
		if (history && ExcludeUnread(
				record.state,
				history->folder() == folder,
				list->indexed()->contains(history))) {
			result += history->chatListUnreadState();
		}
	}
	if (filterId) {
		return result;
	}
	const auto archived = folder->chatListUnreadState();
	result.messages = std::min(result.messages, archived.messages);
	result.chats = std::min(result.chats, archived.chats);
	result.mentions = std::min(result.mentions, archived.mentions);
	result.messagesMuted = result.messages;
	result.chatsMuted = result.chats;
	result.marksMuted = result.marks;
	return result;
}

Dialogs::UnreadState Controller::visibleUnread(
		const Dialogs::UnreadState &total,
		Dialogs::Key except) const {
	const auto entry = except ? except.entry().get() : nullptr;
	if (!entry || !entry->inChatList()) {
		return total - hiddenUnread(0);
	} else if (entry->asFolder()) {
		return total - entry->chatListUnreadState();
	}
	const auto result = total - hiddenUnread(0);
	return hidesUnread(entry->asHistory())
		? result
		: (result - entry->chatListUnreadState());
}

Dialogs::UnreadState Controller::visibleInFilter(FilterId filterId) const {
	const auto list = _session->data().chatsFilters().chatsList(filterId);
	return list->unreadState() - hiddenUnread(filterId);
}

rpl::producer<> Controller::visibilityChanges() const {
	return _visibilityChanges.events();
}

} // namespace AyuQuietInbox
