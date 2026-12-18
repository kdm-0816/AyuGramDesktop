#include "ayu/features/external_share/external_share.h"

#include "apiwrap.h"
#include "base/random.h"
#include "base/timer.h"
#include "chat_helpers/compose/compose_show.h"
#include "data/data_channel.h"
#include "data/data_document.h"
#include "data/data_media_types.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/history_item_helpers.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "mtproto/mtproto_response.h"
#include "mtproto/sender.h"
#include "window/window_session_controller.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QMimeDatabase>
#include <QtCore/QMimeType>
#include <QtCore/QRegularExpression>
#include <QtCore/QUrl>
#include <QtCore/QUuid>
#include <QtGui/QClipboard>
#include <QtGui/QGuiApplication>

namespace AyuExternalShare {
namespace {

constexpr auto kTimeout = crl::time(90 * 1000);

struct Config {
	UserId botId;
	QString username;
	QString origin;

	bool operator==(const Config &) const = default;
};

[[nodiscard]] bool Active(not_null<Main::Session*> session) {
	return !session->isTestMode()
		&& !session->account().loggingOut()
		&& session->domain().started()
		&& session->domain().active().maybeSession() == session;
}

[[nodiscard]] std::optional<Config> ReadConfig(
		not_null<Main::Session*> session) {
	auto file = QFile(QCoreApplication::applicationDirPath()
		+ u"/external-share.json"_q);
	if (!file.open(QIODevice::ReadOnly)) {
		return {};
	}
	const auto json = QJsonDocument::fromJson(file.readAll()).object();
	const auto owner = json.value(u"owner_id"_q).toString();
	const auto bot = json.value(u"bot_id"_q).toString();
	const auto id = bot.toULongLong();
	const auto username = json.value(u"bot_username"_q).toString();
	const auto origin = json.value(u"origin"_q).toString();
	static const auto validName = QRegularExpression(u"\\A[A-Za-z0-9_]+\\z"_q);
	const auto url = QUrl(origin, QUrl::StrictMode);
	auto canonical = QUrl();
	canonical.setScheme(u"https"_q);
	canonical.setHost(url.host());
	if (!session->userId()
		|| owner != QString::number(session->userId().bare)
		|| !id
		|| id > PeerId::kChatTypeMask
		|| bot != QString::number(id)
		|| !validName.match(username).hasMatch()
		|| !url.isValid()
		|| url.host().isEmpty()
		|| origin != canonical.toString(QUrl::FullyEncoded)) {
		return {};
	}
	return Config{ UserId(id), username, origin };
}

[[nodiscard]] bool IsVideoOrGif(not_null<DocumentData*> document) {
	if (document->isVideoFile()
		|| document->isVideoMessage()
		|| document->isGifv()) {
		return true;
	} else if (document->type != FileDocument
		&& document->type != AnimatedDocument) {
		return false;
	}
	auto mime = document->mimeString();
	if (mime.isEmpty() || mime == u"application/octet-stream"_q) {
		mime = QMimeDatabase().mimeTypeForFile(
			document->filename(),
			QMimeDatabase::MatchExtension).name();
	}
	return mime == u"image/gif"_q || mime.startsWith(u"video/"_q);
}

[[nodiscard]] DocumentData *EligibleDocument(HistoryItem *item) {
	const auto media = item ? item->media() : nullptr;
	const auto document = media ? media->document() : nullptr;
	if (!document
		|| !document->id
		|| media->webpage()
		|| media->invoice()
		|| media->ttlSeconds()
		|| !IsVideoOrGif(document)
		|| !IsServerMsgId(item->id)
		|| !item->isRegular()
		|| item->isService()
		|| item->isSponsored()
		|| item->isSending()
		|| item->hasFailed()
		|| item->isUploading()
		|| item->isLocalUpdateMedia()
		|| item->isDeleted()
		|| item->isEphemeral()
		|| IsAnchoredEphemeral(item)
		|| item->ttlDestroyAt()
		|| item->starsPaid()
		|| item->paidType() != PaidPostType::None
		|| item->isAyuNoForwards()) {
		return nullptr;
	}
	const auto peer = item->history()->peer;
	if (!peer->isLoaded()
		|| (peer->isUser() && !peer->isSelf() && !peer->wasFullUpdated())
		|| peer->isAyuNoForwards()) {
		return nullptr;
	}
	return document;
}

[[nodiscard]] bool UnprotectedChat(
		PeerId peer,
		const QVector<MTPChat> &chats) {
	for (const auto &chat : chats) {
		if (chat.type() == mtpc_chat) {
			const auto &data = chat.c_chat();
			if (peerFromChat(data.vid().v) == peer) {
				return !(data.vflags().v & MTPDchat::Flag::f_noforwards);
			}
		} else if (chat.type() == mtpc_channel) {
			const auto &data = chat.c_channel();
			if (peerFromChannel(data.vid().v) == peer) {
				return !data.is_min()
					&& !(data.vflags().v & MTPDchannel::Flag::f_noforwards);
			}
		}
	}
	return false;
}

[[nodiscard]] const MTPDmessage *FindMessage(
		const MTPmessages_Messages &result,
		FullMsgId id) {
	return result.match([](const MTPDmessages_messagesNotModified &)
			-> const MTPDmessage* {
		return nullptr;
	}, [&](const auto &data) -> const MTPDmessage* {
		const auto &messages = data.vmessages().v;
		if (messages.size() != 1
			|| messages.front().type() != mtpc_message
			|| (!peerIsUser(id.peer)
				&& !UnprotectedChat(id.peer, data.vchats().v))) {
			return nullptr;
		}
		const auto &message = messages.front().c_message();
		return (message.vid().v == id.msg.bare
			&& peerFromMTP(message.vpeer_id()) == id.peer)
			? &message
			: nullptr;
	});
}

[[nodiscard]] const MTPDdocument *ShareableDocument(
		const MTPDmessage &message) {
	const auto media = message.vmedia();
	if (!media
		|| media->type() != mtpc_messageMediaDocument
		|| (message.vflags().v & MTPDmessage::Flag::f_noforwards)
		|| message.is_video_processing_pending()
		|| message.vttl_period()
		|| message.vpaid_message_stars()
		|| message.is_paid_suggested_post_stars()
		|| message.is_paid_suggested_post_ton()
		|| message.vquick_reply_shortcut_id()) {
		return nullptr;
	}
	const auto &file = media->c_messageMediaDocument();
	const auto document = file.vdocument();
	if (!document || document->type() != mtpc_document || file.vttl_seconds()) {
		return nullptr;
	}
	const auto &data = document->c_document();
	if (!data.vaccess_hash().v || data.vfile_reference().v.isEmpty()) {
		return nullptr;
	}
	for (const auto &attribute : data.vattributes().v) {
		if (attribute.type() == mtpc_documentAttributeSticker
			|| attribute.type() == mtpc_documentAttributeCustomEmoji
			|| attribute.type() == mtpc_documentAttributeAudio) {
			return nullptr;
		}
	}
	return &data;
}

[[nodiscard]] QString ParseReply(
		const MTPDmessage &reply,
		const Config &config,
		const QString &prefix) {
	const auto from = reply.vfrom_id();
	const auto text = qs(reply.vmessage());
	if (reply.is_out()
		|| (from && peerFromMTP(*from) != peerFromUser(config.botId))
		|| reply.vfwd_from()
		|| reply.vvia_bot_id()
		|| reply.vvia_business_bot_id()
		|| !text.startsWith(prefix)
		|| text == prefix + u"ERROR"_q) {
		return {};
	}
	const auto url = text.mid(prefix.size());
	const auto path = config.origin + u"/v/"_q;
	static const auto token = QRegularExpression(u"\\A[A-Za-z0-9_-]{32}\\z"_q);
	return (url.startsWith(path) && token.match(url.mid(path.size())).hasMatch())
		? url
		: QString();
}

class Request final {
public:
	Request(
		not_null<Main::Session*> session,
		std::weak_ptr<ChatHelpers::Show> show,
		Config config,
		FullMsgId source,
		DocumentId documentId);

	void start();

private:
	template <typename Method, typename Done>
	void call(Method &&method, Done done) {
		_api.request(std::move(method)).done(std::move(done)).fail([=](
				const MTP::Error &error) {
			if (MTP::IgnoreError(error)) {
				_session->externalShareLifetime().destroy();
			} else {
				finish();
			}
		}).handleFloodErrors().send();
	}

	[[nodiscard]] bool current() const;
	void resolved(const MTPcontacts_ResolvedPeer &result);
	void fetchSource();
	void send(const MTPDdocument &document);
	void checkReply();
	void finish(QString url = {});

	const not_null<Main::Session*> _session;
	const std::weak_ptr<ChatHelpers::Show> _show;
	const Config _config;
	const FullMsgId _source;
	const DocumentId _documentId;
	const QString _caption;
	const QString _prefix;
	MTPInputPeer _bot;
	FullMsgId _reply;
	bool _sent = false;
	MTP::Sender _api;
	base::Timer _timeout;

};

Request::Request(
	not_null<Main::Session*> session,
	std::weak_ptr<ChatHelpers::Show> show,
	Config config,
	FullMsgId source,
	DocumentId documentId)
: _session(session)
, _show(std::move(show))
, _config(std::move(config))
, _source(source)
, _documentId(documentId)
, _caption(u"share:v1:"_q + QString::fromLatin1(
	QUuid::createUuid().toRfc4122().toHex()))
, _prefix(_caption + u'\n')
, _api(&session->mtp())
, _timeout([=] { finish(); }) {
}

bool Request::current() const {
	const auto item = _session->data().message(_source);
	const auto document = EligibleDocument(item);
	return document
		&& document->id == _documentId
		&& Active(_session)
		&& ReadConfig(_session) == _config;
}

void Request::start() {
	if (!current()) {
		return finish();
	}
	_session->domain().activeSessionChanges() | rpl::on_next([=](
			Main::Session *active) {
		if (active != _session) {
			_session->externalShareLifetime().destroy();
		}
	}, _session->externalShareLifetime());
	_timeout.callOnce(kTimeout);
	call(MTPcontacts_ResolveUsername(
		MTP_flags(0),
		MTP_string(_config.username),
		MTP_string()
	), [=](const MTPcontacts_ResolvedPeer &result) {
		resolved(result);
	});
}

void Request::resolved(const MTPcontacts_ResolvedPeer &result) {
	const auto &data = result.data();
	const auto bot = peerFromUser(_config.botId);
	if (peerFromMTP(data.vpeer()) != bot) {
		return finish();
	}
	for (const auto &user : data.vusers().v) {
		if (user.type() != mtpc_user) {
			continue;
		}
		const auto &info = user.c_user();
		if (info.vid().v != _config.botId.bare) {
			continue;
		}
		const auto hash = info.vaccess_hash();
		if (!info.is_bot()
			|| info.is_deleted()
			|| info.is_min()
			|| !hash
			|| !hash->v) {
			return finish();
		}
		_bot = MTP_inputPeerUser(info.vid(), *hash);
		_session->data().processUsers(data.vusers());
		const auto peer = _session->data().peer(_source.peer);
		if (const auto source = peer->asUser()) {
			call(MTPusers_GetFullUser(source->inputUser()), [=](
					const MTPusers_UserFull &result) {
				const auto &full = result.data().vfull_user().data();
				if (peerFromUser(full.vid()) != _source.peer
					|| full.is_noforwards_my_enabled()
					|| full.is_noforwards_peer_enabled()) {
					return finish();
				}
				fetchSource();
			});
		} else {
			fetchSource();
		}
		return;
	}
	finish();
}

void Request::fetchSource() {
	const auto ids = MTP_vector<MTPInputMessage>(
		1,
		MTP_inputMessageID(MTP_int(_source.msg)));
	const auto done = [=](const MTPmessages_Messages &result) {
		const auto message = FindMessage(result, _source);
		const auto document = message ? ShareableDocument(*message) : nullptr;
		if (!document || document->vid().v != _documentId || !current()) {
			return finish();
		}
		send(*document);
	};
	const auto peer = _session->data().peer(_source.peer);
	if (const auto channel = peer->asChannel()) {
		call(MTPchannels_GetMessages(channel->inputChannel(), ids), done);
	} else {
		call(MTPmessages_GetMessages(ids), done);
	}
}

void Request::send(const MTPDdocument &document) {
	_session->data().newItemAdded() | rpl::on_next([=](
			not_null<HistoryItem*> item) {
		const auto bot = peerFromUser(_config.botId);
		if (!_reply
			&& item->history()->peer->id == bot
			&& item->from()->id == bot
			&& !item->out()
			&& item->isRegular()
			&& IsServerMsgId(item->id)
			&& item->originalText().text.startsWith(_prefix)) {
			_reply = item->fullId();
			checkReply();
		}
	}, _session->externalShareLifetime());
	const auto media = MTP_inputMediaDocument(
		MTP_flags(0),
		MTP_inputDocument(
			document.vid(),
			document.vaccess_hash(),
			document.vfile_reference()),
		MTPInputPhoto(),
		MTPint(),
		MTPint(),
		MTP_string());
	call(MTPmessages_SendMedia(
		MTP_flags(0),
		_bot,
		MTPInputReplyTo(),
		media,
		MTP_string(_caption),
		MTP_long(base::RandomValue<uint64>()),
		MTPReplyMarkup(),
		MTP_vector<MTPMessageEntity>(),
		MTPint(),
		MTPint(),
		MTP_inputPeerEmpty(),
		MTPInputQuickReplyShortcut(),
		MTPlong(),
		MTPlong(),
		MTPSuggestedPost()
	), [=](const MTPUpdates &updates) {
		_sent = true;
		checkReply();
		_session->api().applyUpdates(updates);
	});
}

void Request::checkReply() {
	if (!_sent || !_reply) {
		return;
	}
	// AyuGram can filter message text before notifying the UI.
	call(MTPmessages_GetMessages(MTP_vector<MTPInputMessage>(
		1,
		MTP_inputMessageID(MTP_int(_reply.msg))
	)), [=](const MTPmessages_Messages &result) {
		const auto message = FindMessage(result, _reply);
		finish(message ? ParseReply(*message, _config, _prefix) : QString());
	});
}

void Request::finish(QString url) {
	const auto session = _session;
	const auto show = _show.lock();
	const auto active = Active(session);
	const auto success = !url.isEmpty() && current();
	session->externalShareLifetime().destroy();
	if (!active) {
		return;
	}
	const auto text = success
		? u"외부 링크를 복사했습니다."_q
		: u"외부 링크를 만들지 못했습니다."_q;
	if (show && show->valid() && &show->session() == session
		&& !show->toastParent()->isHidden()) {
		show->showToast(text);
	} else if (const auto window = session->tryResolveWindow()) {
		window->showToast(text);
	}
	if (success) {
		QGuiApplication::clipboard()->setText(url);
	}
}

} // namespace

void AddAction(
		const Ui::Menu::MenuCallback &addAction,
		const std::shared_ptr<ChatHelpers::Show> &show,
		not_null<HistoryItem*> item,
		DocumentData *expected,
		const style::icon *icon,
		Fn<bool()> stillCurrent) {
	const auto document = EligibleDocument(item);
	const auto session = &item->history()->session();
	if (!document || (expected && document != expected) || !Active(session)) {
		return;
	}
	const auto config = ReadConfig(session);
	if (!config) {
		return;
	}
	const auto source = item->fullId();
	const auto documentId = document->id;
	const auto weak = std::weak_ptr<ChatHelpers::Show>(show);
	addAction(u"외부 링크로 공유하기"_q, crl::guard(session, [=] {
		const auto ui = weak.lock();
		if (!ui || !ui->valid() || &ui->session() != session
			|| !Active(session) || (stillCurrent && !stillCurrent())) {
			return;
		}
		auto &pending = session->externalShareLifetime();
		if (pending) {
			ui->showToast(u"외부 링크를 만드는 중입니다."_q);
			return;
		}
		pending.make_state<Request>(
			session,
			weak,
			*config,
			source,
			documentId)->start();
	}), icon);
}

} // namespace AyuExternalShare
