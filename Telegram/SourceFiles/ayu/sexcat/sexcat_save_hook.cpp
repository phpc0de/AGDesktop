// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#include "ayu/sexcat/sexcat_save_hook.h"

#include "ayu/ayu_settings.h"
#include "ayu/sexcat/sexcat_database.h"
#include "ayu/sexcat/sexcat_hash_store.h"
#include "ayu/sexcat/sexcat_shell_watch.h"
#include "ayu/utils/ayu_log.h"
#include "ayu/utils/telegram_helpers.h"
#include "base/unixtime.h"
#include "base/unique_qptr.h"
#include "core/application.h"
#include "core/file_location.h"
#include "core/mime_type.h"
#include "data/data_document.h"
#include "data/data_download_manager.h"
#include "data/data_peer.h"
#include "data/data_photo.h"
#include "data/data_session.h"
#include "history/history.h"
#include "history/history_item.h"
#include "lang_auto.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "rpl/rpl.h"
#include "storage/storage_account.h"
#include "styles/style_menu_icons.h"
#include "styles/style_widgets.h"
#include "ui/text/text_entity.h"
#include "ui/toast/toast.h"
#include "ui/widgets/menu/menu_action.h"
#include "ui/widgets/menu/menu_add_action_callback.h"
#include "ui/widgets/menu/menu_add_action_callback_factory.h"
#include "ui/widgets/popup_menu.h"
#include "window/window_controller.h"
#include "window/window_session_controller.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMenu>
#include <QRegularExpression>
#include <algorithm>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif // Q_OS_WIN
#include <map>
#include <optional>
#include <set>
#include <vector>

namespace SexCat {
namespace {

constexpr auto kSexCatToastDuration = crl::time(3000);

struct PendingSaveAs {
	FullMsgId contextId;
	QStringList sourceTags;
};

constexpr auto kPendingSaveAsMax = 512;

std::map<DocumentData*, PendingSaveAs> &PendingMap() {
	static std::map<DocumentData*, PendingSaveAs> result;
	return result;
}

// WHY: entries leave the map when the download finishes
// (NotifyDocumentSaved) or dies (Forget callback); a TTL would strip
// the rename context from long downloads, which kept reproducing Q49.

[[nodiscard]] bool Enabled() {
	return AyuSettings::getInstance().sexcatEnabled();
}

void LogFailure(const QString &message) {
	Ayu::Log::Write(u"sexcat"_q, message);
}

constexpr auto kMaxDownloadedShas = 64;

std::map<QString, QByteArray> &DownloadedShaMap() {
	static std::map<QString, QByteArray> result;
	return result;
}

[[nodiscard]] std::optional<QByteArray> TakeDownloadedSha(
		const QString &path) {
	auto &map = DownloadedShaMap();
	const auto i = map.find(path);
	if (i == end(map)) {
		return std::nullopt;
	}
	auto sha = std::move(i->second);
	map.erase(i);
	return sha;
}

void ShowToastText(QString text) {
	auto config = Ui::Toast::Config{
		.text = TextWithEntities{ std::move(text) },
		.duration = kSexCatToastDuration,
	};
	if (const auto window = Core::App().activeWindow()) {
		if (const auto controller = window->sessionController()) {
			controller->showToast(std::move(config));
			return;
		}
	}
	Ui::Toast::Show(std::move(config));
}

void ShowSavedToast() {
	ShowToastText(tr::lng_sexcat_saved_toast(tr::now));
}

constexpr auto kMaxSowTagLength = 64;
constexpr auto kMaxRetroTagChoices = 32;

[[nodiscard]] QString CleanSaveNameText(const QString &raw) {
	static const auto illegal = u"\\/:*?\"<>|"_q;
	auto cleaned = QString();
	cleaned.reserve(raw.size());
	auto index = 0;
	while (index < raw.size()) {
		const auto ch = raw.at(index);
		if (ch.isHighSurrogate()
			&& index + 1 < raw.size()
			&& raw.at(index + 1).isLowSurrogate()) {
			cleaned += ch;
			cleaned += raw.at(index + 1);
			++index;
		} else if (ch.category() == QChar::Other_Control
			|| ch.isSurrogate()
			|| illegal.contains(ch)) {
			cleaned += u' ';
		} else {
			cleaned += ch;
		}
		++index;
	}
	const auto isEdgeJunk = [](QChar ch) {
		return ch == u' ' || ch == u'.';
	};
	auto start = 0;
	auto end = cleaned.size();
	while (start < end && isEdgeJunk(cleaned.at(start))) {
		++start;
	}
	while (end > start && isEdgeJunk(cleaned.at(end - 1))) {
		--end;
	}
	return cleaned.mid(start, end - start);
}

// WHY: a cut inside a surrogate pair leaves a lone half in the name,
// which Windows can create but Explorer and players cannot address.
[[nodiscard]] QString LeftAtCodePoint(const QString &text, int limit) {
	if (limit >= text.size()) {
		return text;
	}
	auto out = text.left(limit);
	if (!out.isEmpty() && out.at(out.size() - 1).isHighSurrogate()) {
		out.chop(1);
	}
	return out;
}

[[nodiscard]] QString SqueezeSpaces(const QString &raw) {
	auto out = QString();
	auto pending = false;
	for (const auto ch : raw) {
		if (ch.isSpace()) {
			pending = true;
		} else {
			if (pending && !out.isEmpty()) {
				out += u' ';
			}
			pending = false;
			out += ch;
		}
	}
	return out;
}

[[nodiscard]] QString CleanSowTag(const QString &raw) {
	auto text = raw;
	while (!text.isEmpty() && text.at(0) == u'#') {
		text.remove(0, 1);
	}
	text = CleanSaveNameText(text);
	return LeftAtCodePoint(text, kMaxSowTagLength);
}

void ShowSowTagToast(const QString &tag) {
	ShowToastText(u"Saved to sow list: #%1"_q.arg(tag));
}

// WHY: the client's own hashtag parsing (message entities, and the
// HashtagClickHandler built from them) already accepts any script, so
// entities are the primary source; the unicode regex only covers texts
// that carry no entities at all.
[[nodiscard]] QString CleanTagToken(const QString &raw) {
	auto text = raw;
	while (!text.isEmpty() && text.at(0) == u'#') {
		text.remove(0, 1);
	}
	while (!text.isEmpty()) {
		const auto cat = text.back().category();
		if (text.back() == u'#'
			|| cat == QChar::Punctuation_Close
			|| cat == QChar::Punctuation_FinalQuote
			|| cat == QChar::Punctuation_Other) {
			text.chop(1);
		} else {
			break;
		}
	}
	return LeftAtCodePoint(CleanSaveNameText(text), kMaxSowTagLength);
}

struct HashtagParts {
	QStringList tags;
	QString description;
};

// Tags in order plus the caption text with every hashtag span removed.
[[nodiscard]] HashtagParts SplitHashtags(const TextWithEntities &text) {
	auto spans = std::vector<std::pair<int, int>>();
	auto tags = QStringList();
	const auto push = [&](int offset, int length) {
		const auto token = CleanTagToken(text.text.mid(offset, length));
		if (token.isEmpty() || tags.contains(token)) {
			return;
		}
		tags.push_back(token);
		spans.emplace_back(offset, length);
	};
	for (const auto &entity : text.entities) {
		if (entity.type() == EntityType::Hashtag) {
			push(entity.offset(), entity.length());
		}
	}
	if (spans.empty()) {
		static const QRegularExpression pattern(u"#([^\\s#]{1,64})"_q);
		auto match = pattern.match(text.text);
		while (match.hasMatch()) {
			push(match.capturedStart(), match.capturedLength());
			match = pattern.match(text.text, match.capturedEnd());
		}
	}
	if (tags.isEmpty()) {
		return {};
	}
	auto raw = QString();
	auto last = 0;
	for (const auto &[offset, length] : spans) {
		raw += text.text.mid(last, offset - last);
		last = offset + length;
	}
	raw += text.text.mid(last);
	return { .tags = std::move(tags), .description = CleanSaveNameText(SqueezeSpaces(raw)) };
}

struct NameParts {
	QStringList tags;
	QString title;
	int partIndex = 0;
	int partCount = 0;
};

// Q49: boilerplate-stripped caption text, cleaned for a filename.
[[nodiscard]] QString NameBlobFrom(const QString &raw) {
	auto text = raw;
	static const auto synopsis = QRegularExpression(
		u"剧情简介|劇情簡介|內容簡介|资源简介|資源簡介"_q);
	if (const auto i = synopsis.match(text).capturedStart(); i >= 0) {
		text = text.left(i);
	}
	static const auto junk = QRegularExpression(
		u"(来源|來源)[:：]\\s*\\S*|(标签|標簽|標籤)[:：]\\s*(#[^\\s#]+\\s*)*|加入我的频道\\s*[@～～]?\\S*|更多精彩TG\\S*|更多完整版\\S*|点击置顶\\S*|点击提取\\S*|https?://\\S+|@[A-Za-z0-9_]{3,32}"_q);
	text.remove(junk);
	text.remove(u"标题:"_q);
	text.remove(u"標題:"_q);
	text.remove(u"标题："_q);
	text.remove(u"標題："_q);
	return CleanSaveNameText(SqueezeSpaces(text));
}

// Tags of the item and its album siblings; the blob comes from
// the first caption text left after hashtag removal (album captions sit
// on the first item, videos alone carry none).
[[nodiscard]] NameParts AugmentNameParts(HistoryItem *item) {
	auto result = NameParts{};
	if (!item || !item->isRegular()) {
		return result;
	}
	const auto collect = [&](HistoryItem *groupItem) {
		auto parts = SplitHashtags(groupItem->originalText());
		for (const auto &tag : parts.tags) {
			if (!result.tags.contains(tag)) {
				result.tags.push_back(tag);
			}
		}
		if (result.title.isEmpty() && !parts.description.isEmpty()) {
			result.title = NameBlobFrom(parts.description);
		}
	};
	collect(item);
	if (const auto group = item->history()->owner().groups().find(item)) {
		auto index = 0;
		for (const auto &groupItem : group->items) {
			if (&*groupItem == item) {
				result.partIndex = index;
			} else {
				collect(groupItem.get());
			}
			++index;
		}
		result.partCount = int(group->items.size());
	}
	return result;
}

[[nodiscard]] QString TagFromLink(const ClickHandlerPtr &link) {
	if (!link || link->getTextEntity().type != EntityType::Hashtag) {
		return {};
	}
	return CleanSowTag(link->dragText());
}

void SaveSowTag(const QString &raw) {
	const auto tag = CleanSowTag(raw);
	if (tag.isEmpty()) {
		return;
	}
	if (!Database::instance().Enabled()) {
		LogFailure(u"database unavailable, sow tag not recorded: "_q + tag);
		return;
	}
	Database::instance().RecordTag(tag);
	ShowSowTagToast(tag);
}

[[nodiscard]] int ResolveAttachIndex(HistoryItem *item) {
	if (!item) {
		return 0;
	}
	const auto group = item->history()->owner().groups().find(item);
	if (!group) {
		return 0;
	}
	auto index = 0;
	for (const auto &groupItem : group->items) {
		if (&*groupItem == item) {
			return index;
		}
		++index;
	}
	return 0;
}

// Q52: a sow tag is an arbitrary string label, not a peer.
struct SourceOrigin {
	int64 peerId = 0;
	int64 msgId = 0;
	int64 groupId = 0;
	QString title;
	QString tag;
	QStringList tags;
	int attach = 0;

	[[nodiscard]] bool known() const {
		return peerId != 0 && msgId != 0;
	}
};

[[nodiscard]] SourceOrigin OriginFromItem(
		HistoryItem *item,
		QStringList tags,
		int attachOverride = 0) {
	auto origin = SourceOrigin{ .tags = std::move(tags) };
	if (!item || !item->isRegular()) {
		origin.tag = origin.tags.value(0);
		return origin;
	}
	if (const auto peer = item->history()->peer) {
		origin.peerId = int64(peer->id.value);
		origin.title = peer->name();
	}
	origin.msgId = int64(item->id.bare);
	origin.groupId = int64(item->groupId().value);
	origin.attach = attachOverride ? attachOverride : ResolveAttachIndex(item);
	if (origin.tags.isEmpty()) {
		origin.tags = SourceTagsForItem(item);
	}
	origin.tag = origin.tags.value(0);
	return origin;
}

[[nodiscard]] Entry SourceEntryForPending(
		const SourceOrigin &origin,
		int64 fileSize) {
	return Entry{
		.file_size = fileSize,
		.src_peer_id = origin.peerId,
		.src_msg_id = origin.msgId,
		.src_group_id = origin.groupId,
		.src_title = origin.title,
		.src_tag = origin.tag,
		.src_attach = origin.attach,
	};
}

constexpr auto kMaxDuplicatePathProbes = 3;
constexpr auto kMaxPendingRehashRows = 256;
constexpr auto kPendingPositionTtl = 6 * 60 * 60;

void DedupeOrRecordHashed(
		QString savedPath,
		int64 fileSize,
		SourceOrigin origin,
		QByteArray sha256,
		int64 existingRowId,
		bool announce) {
	const auto sha = sha256;
	// Q80: a pending row written at download start becomes this record.
	const auto pendingId = (existingRowId > 0)
		? existingRowId
		: (origin.known()
			? Database::instance().ConsumePendingPosition(
				SourceEntryForPending(origin, fileSize),
				savedPath)
			: 0);
	// WHY: same-sha content must not grow the library, but a fresh
	// copy still becomes the live carrier when every older one is gone.
	const auto hits = Database::instance().LookupByHash(sha);
	auto liveHits = std::vector<Entry>();
	auto trashed = false;
	for (const auto &hit : hits) {
		if (hit.deleted_at != 0) {
			trashed = true;
		} else {
			liveHits.push_back(hit);
		}
	}
	const auto restorable = trashed && liveHits.empty();
	auto live = false;
	// probing every duplicate would walk the disk on each save
	for (auto i = 0;
		i < kMaxDuplicatePathProbes && i < int(liveHits.size());
		++i) {
		if (QFileInfo::exists(liveHits[i].saved_path)) {
			live = true;
			break;
		}
	}
	if (live) {
		if (pendingId > 0) {
			Database::instance().UpdateRowSha(pendingId, sha);
			Database::instance().ReplaceSourceTags(pendingId, origin.tags);
		}
		LogFailure(u"duplicate content, record kept: "_q + savedPath);
	} else if (!liveHits.empty()) {
		Database::instance().Relink(liveHits.front().id, savedPath);
		if (pendingId > 0) {
			Database::instance().DropUnhashedRecord(pendingId);
		}
		LogFailure(u"duplicate content relinked to new copy: "_q + savedPath);
	} else if (pendingId > 0) {
		Database::instance().UpdateRowSha(pendingId, sha);
		Database::instance().ReplaceSourceTags(pendingId, origin.tags);
	} else {
		auto entry = Entry{
			.sha256 = sha,
			.file_name = QFileInfo(savedPath).fileName(),
			.saved_path = savedPath,
			.file_size = fileSize,
			.src_peer_id = origin.peerId,
			.src_msg_id = origin.msgId,
			.src_group_id = origin.groupId,
			.src_title = origin.title,
			.src_tag = origin.tag,
			.src_attach = origin.attach,
			.saved_at = base::unixtime::now(),
		};
		const auto recordId = Database::instance().RecordSaved(std::move(entry));
		if (recordId <= 0) {
			return;
		}
		Database::instance().ReplaceSourceTags(recordId, origin.tags);
	}
	for (const auto &tag : origin.tags) {
		Database::instance().RecordTag(tag);
	}
	HashStore::WriteAds(
		savedPath,
		sha,
		PeerId(uint64(origin.peerId)),
		MsgId(origin.msgId));
	if (announce) {
		if (restorable) {
			Ui::Toast::Show(
				tr::lng_sexcat_previously_downloaded(tr::now));
		} else {
			ShowSavedToast();
		}
	}
}

// WHY: the row is written before hashing, so a restart cannot lose
// it; the sha is backfilled once the hash queue reaches the file.
int64 PersistRecord(
		const QString &savedPath,
		int64 fileSize,
		const SourceOrigin &origin,
		bool announce) {
	auto entry = Entry{
		.file_name = QFileInfo(savedPath).fileName(),
		.saved_path = savedPath,
		.file_size = fileSize,
		.src_peer_id = origin.peerId,
		.src_msg_id = origin.msgId,
		.src_group_id = origin.groupId,
		.src_title = origin.title,
		.src_tag = origin.tag,
		.src_attach = origin.attach,
		.saved_at = base::unixtime::now(),
	};
	const auto id = Database::instance().RecordSaved(std::move(entry));
	if (id > 0 && announce) {
		ShowSavedToast();
	}
	return id;
}

void FinishHashedRecord(
		int64 rowId,
		const QString &savedPath,
		SourceOrigin origin,
		QByteArray sha256) {
	if (rowId <= 0) {
		return;
	}
	if (sha256.isEmpty()) {
		// the row stays unhashed and is requeued on the next launch
		LogFailure(u"Failed to hash %1, record left pending rehash"_q.arg(savedPath));
		return;
	}
	const auto sha = sha256;
	// WHY: same-sha content must not grow the library, but a fresh
	// copy still becomes the live carrier when every older one is gone.
	const auto hits = Database::instance().LookupByHash(sha);
	auto liveHits = std::vector<Entry>();
	auto trashed = false;
	for (const auto &hit : hits) {
		if (hit.deleted_at != 0) {
			trashed = true;
		} else {
			liveHits.push_back(hit);
		}
	}
	const auto restorable = trashed && liveHits.empty();
	auto live = false;
	for (auto i = 0;
		i < kMaxDuplicatePathProbes && i < int(liveHits.size());
		++i) {
		if (QFileInfo::exists(liveHits[i].saved_path)) {
			live = true;
			break;
		}
	}
	if (live) {
		Database::instance().UpdateRowSha(rowId, sha);
		LogFailure(u"duplicate content, record kept: "_q + savedPath);
	} else if (!liveHits.empty()) {
		Database::instance().Relink(liveHits.front().id, savedPath);
		Database::instance().DropUnhashedRecord(rowId);
		LogFailure(u"duplicate content relinked to new copy: "_q + savedPath);
	} else if (Database::instance().UpdateRowSha(rowId, sha)) {
		if (restorable) {
			Ui::Toast::Show(
				tr::lng_sexcat_previously_downloaded(tr::now));
		}
		if (origin.known()) {
			auto source = Entry{
				.sha256 = sha,
				.src_peer_id = origin.peerId,
				.src_msg_id = origin.msgId,
				.src_group_id = origin.groupId,
				.src_title = origin.title,
				.src_tag = origin.tag,
				.src_attach = origin.attach,
			};
			Database::instance().BackfillSourceByHash(sha, source);
		}
	}
	for (const auto &tag : origin.tags) {
		Database::instance().RecordTag(tag);
	}
	HashStore::WriteAds(
		savedPath,
		sha,
		PeerId(uint64(origin.peerId)),
		MsgId(origin.msgId));
}

void ResolveHashAndPersist(
		QString savedPath,
		int64 fileSize,
		SourceOrigin origin,
		bool announce,
		int64 existingRowId = 0) {
	if (const auto sha = TakeDownloadedSha(savedPath)) {
		DedupeOrRecordHashed(
			std::move(savedPath),
			fileSize,
			std::move(origin),
			std::move(*sha),
			existingRowId,
			announce);
		return;
	}
	if (const auto hit = HashStore::ReadAds(savedPath)) {
		if (hit->sha256.size() == 32) {
			DedupeOrRecordHashed(
				std::move(savedPath),
				fileSize,
				std::move(origin),
				std::move(hit->sha256),
				existingRowId,
				announce);
			return;
		}
	}
	// Q80: a pending download-start row carries this position already.
	const auto pendingId = (existingRowId > 0)
		? existingRowId
		: (origin.known()
			? Database::instance().ConsumePendingPosition(
				SourceEntryForPending(origin, fileSize),
				savedPath)
			: 0);
	const auto rowId = (pendingId > 0)
		? pendingId
		: PersistRecord(savedPath, fileSize, origin, announce);
	if (rowId <= 0) {
		return;
	}
	Database::instance().ReplaceSourceTags(rowId, origin.tags);
	HashStore::HashFileAsync(
		savedPath,
		[=, path = savedPath, origin = origin](QByteArray sha256) mutable {
			FinishHashedRecord(
				rowId,
				path,
				std::move(origin),
				std::move(sha256));
		});
}

[[nodiscard]] std::optional<Entry> FindRecordedForDocument(
		not_null<DocumentData*> document,
		const QString &toFile,
		FullMsgId contextId = {}) {
	const auto info = QFileInfo(toFile);
	const auto fileMatches = (document->size > 0
		&& info.isFile()
		&& info.size() == document->size);
	const auto ads = fileMatches ? HashStore::ReadAds(toFile) : std::nullopt;
	if (fileMatches) {
		if (auto hit = Database::instance().FindByPath(toFile, document->size)) {
			if (hit->sha256.size() == 32
				&& (!ads || ads->sha256 == hit->sha256)) {
				return hit;
			}
		}
	}
	auto item = (HistoryItem *)nullptr;
	if (!contextId) {
		const auto i = PendingMap().find(document.get());
		if (i != end(PendingMap())) {
			contextId = i->second.contextId;
		}
	}
	item = contextId ? document->owner().message(contextId) : nullptr;
	if (!item || !item->isRegular()) {
		return std::nullopt;
	}
	const auto peer = item->history()->peer;
	// Sidecar sha proves toFile really holds the pinned attachment.
	const auto attach = ResolveAttachIndex(item);
	for (const auto &entry
		: Database::instance().LookupBySource(peer->id, item->id)) {
		if (entry.src_attach != attach
			|| entry.file_size != document->size) {
			continue;
		}
		// Q80: nothing yet at toFile — a recorded row for this
		// (peer, msg, attach) position skips the download instantly.
		if (!fileMatches) {
			if (entry.saved_path.isEmpty()) {
				// download-start marker, trusted only while fresh
				return (base::unixtime::now() - entry.saved_at
					< kPendingPositionTtl)
					? std::optional<Entry>(entry)
					: std::nullopt;
			}
			return QFileInfo::exists(entry.saved_path)
				? std::optional<Entry>(entry)
				: std::nullopt;
		} else if (entry.sha256.size() != 32) {
			continue;
		}
		return (ads && ads->sha256 == entry.sha256)
			? std::optional<Entry>(entry)
			: std::nullopt;
	}
	return std::nullopt;
}

constexpr auto kAugmentedNameTries = 100;
constexpr auto kMaxNameTags = 8;
constexpr auto kMaxDialogTitleNameLength = 120;
constexpr auto kMinNameLimit = 40;
constexpr auto kMaxPathComponent = 255;
// WHY: MAX_PATH counts the terminating NUL, so 260 is one over.
constexpr auto kMaxWinPath = 259;

[[nodiscard]] bool IsReservedWindowsName(const QString &name) {
	static const auto reserved = [] {
		auto names = std::vector<QString>{
			u"CON"_q, u"PRN"_q, u"AUX"_q, u"NUL"_q,
		};
		for (auto i = 1; i != 10; ++i) {
			const auto digit = QString::number(i);
			names.push_back(u"COM"_q + digit);
			names.push_back(u"LPT"_q + digit);
		}
		return names;
	}();
	const auto dot = name.indexOf(u'.');
	const auto stem = (dot >= 0) ? name.left(dot) : name;
	for (const auto &reservedName : reserved) {
		if (stem.compare(reservedName, Qt::CaseInsensitive) == 0) {
			return true;
		}
	}
	return false;
}

// WHY: Windows caps the whole target path, not the name alone, so the
// budget comes from the target directory; trimming order is title,
// then tags, then the original stem — never a whole abandon.
[[nodiscard]] int NameLimitForDir(const QString &dir) {
	const auto used = dir.isEmpty() ? 0 : int(dir.size()) + 1;
	return std::clamp(kMaxWinPath - used, kMinNameLimit, kMaxPathComponent);
}

[[nodiscard]] bool SegmentIsKnownTags(
		const QString &segment,
		const QStringList &tags) {
	auto seen = false;
	for (const auto &token : segment.split(u' ')) {
		if (token.isEmpty()) {
			continue;
		} else if (!token.startsWith(u'#') || !tags.contains(token.mid(1))) {
			return false;
		}
		seen = true;
	}
	return seen;
}

// Q49 naming: "<stem> - <blob> - <#tags>.<ext>", absent segments and
// their separators dropped; the blob is the only soft segment.
// WHY: Windows takes the extension from the last dot, so the original
// name's extension stays pinned at the very end.
[[nodiscard]] QString BuildAugmentedName(
		const QString &original,
		const NameParts &parts,
		int limit,
		bool withPart) {
	const auto dot = original.lastIndexOf(u'.');
	auto stem = CleanSaveNameText((dot > 0) ? original.left(dot) : original);
	auto ext = (dot > 0) ? original.mid(dot) : QString();
	if (!ext.isEmpty()) {
		const auto content = CleanSaveNameText(ext.mid(1));
		ext = content.isEmpty() ? QString() : u'.' + content;
	}
	if (stem.isEmpty()) {
		return {};
	}
	auto tags = QStringList();
	for (const auto &tag : parts.tags.mid(0, kMaxNameTags)) {
		tags.push_back(u"#%1"_q.arg(tag));
	}
	// exact idempotency: conforming names carry every non-empty segment,
	// so legacy tags-first names still re-wrap to the current grammar
	const auto tagSegment = tags.join(u' ');
	auto segments = stem.split(u" - "_q);
	// WHY: a save-as pass capped at 120 chars baked a truncated copy of
	// the blob and tags into the stem; leaving it in yields stacked
	// double segments that hit the Windows MAX_PATH wall.
	auto stemSegments = QStringList();
	for (const auto &segment : segments) {
		if (segment.isEmpty()) {
			continue;
		}
		const auto truncatedBlob = !parts.title.isEmpty()
			&& parts.title.startsWith(segment)
			&& segment.size() < parts.title.size();
		const auto staleTags = SegmentIsKnownTags(segment, tags);
		if (truncatedBlob || staleTags) {
			continue;
		}
		stemSegments.push_back(segment);
	}
	// WHY: the stem may itself prefix the title; keep the first segment rather than an empty one.
	if (stemSegments.isEmpty() && !segments.isEmpty()) {
		stemSegments.push_back(segments.front());
	}
	segments = stemSegments;
	stem = segments.join(u" - "_q);
	if ((parts.title.isEmpty() || segments.contains(parts.title))
		&& (tagSegment.isEmpty() || segments.contains(tagSegment))) {
		return {};
	}
	if (withPart && parts.partCount > 1) {
		const auto marker = u" part%1"_q.arg(parts.partIndex + 1);
		if (!stem.endsWith(marker)) {
			stem += marker;
		}
	}
	if (IsReservedWindowsName(stem)) {
		stem = u"_"_q + stem;
	}
	const auto assembled = [&](const QString &blob, int tagCount) {
		auto segments = QStringList{ stem };
		if (!blob.isEmpty()) {
			segments.push_back(blob);
		}
		if (tagCount > 0) {
			segments.push_back(tags.mid(0, tagCount).join(u' '));
		}
		return segments.join(u" - "_q) + ext;
	};
	auto tagCount = int(tags.size());
	while (tagCount > 0
		&& assembled(QString(), tagCount).size() > limit) {
		--tagCount;
	}
	auto fixed = assembled(QString(), tagCount);
	if (fixed.size() > limit) {
		const auto keep = limit - ext.size() - 1;
		if (keep < 4) {
			return {};
		}
		stem = stem.left(keep).trimmed();
		fixed = assembled(QString(), tagCount);
	}
	auto blob = parts.title;
	if (!blob.isEmpty()) {
		const auto budget = limit - fixed.size() - int(u" - "_q.size());
		blob = (budget >= 2) ? LeftAtCodePoint(blob, budget) : QString();
		while (!blob.isEmpty()
			&& (blob.endsWith(u' ')
				|| blob.endsWith(u'-')
				|| blob.endsWith(u'.'))) {
			blob.chop(1);
		}
		while (!blob.isEmpty()
			&& (blob.startsWith(u' ')
				|| blob.startsWith(u'-')
				|| blob.startsWith(u'.'))) {
			blob.remove(0, 1);
		}
	}
	const auto result = assembled(blob, tagCount);
	return (result == original) ? QString() : result;
}

[[nodiscard]] QString BuildLegacyRebuildName(
		const QString &original,
		const NameParts &parts,
		int limit,
		bool withPart) {
	const auto dot = original.lastIndexOf(u'.');
	auto rest = CleanSaveNameText((dot > 0) ? original.left(dot) : original);
	auto ext = (dot > 0) ? original.mid(dot) : QString();
	if (!ext.isEmpty()) {
		const auto content = CleanSaveNameText(ext.mid(1));
		ext = content.isEmpty() ? QString() : u'.' + content;
	}
	if (rest.isEmpty()) {
		return {};
	}
	auto peeled = QStringList();
	auto spillTokens = QStringList();
	auto tokens = rest.split(u' ', Qt::SkipEmptyParts);
	while (!tokens.isEmpty()
		&& tokens.front().startsWith(u'#')
		&& tokens.front().size() <= kMaxSowTagLength) {
		const auto token = tokens.takeFirst();
		peeled.push_back(token.mid(1));
		spillTokens.push_back(token);
	}
	if (peeled.isEmpty()) {
		return {};
	}
	auto spill = QStringList();
	auto rawTags = QStringList();
	if (parts.tags.isEmpty()) {
		if (int(peeled.size()) > kMaxNameTags) {
			spill = spillTokens.mid(kMaxNameTags);
			peeled = peeled.mid(0, kMaxNameTags);
		}
		rawTags = peeled;
	} else {
		spill = spillTokens;
		rawTags = parts.tags;
	}
	rest = tokens.join(u' ');
	if (rest.isEmpty()) {
		return {};
	}
	if (!spill.isEmpty()) {
		rest += u' ' + spill.join(u' ');
	}
	if (withPart && parts.partCount > 1) {
		const auto marker = u" part%1"_q.arg(parts.partIndex + 1);
		if (!rest.endsWith(marker)) {
			rest += marker;
		}
	}
	if (IsReservedWindowsName(rest)) {
		rest = u"_"_q + rest;
	}
	auto tags = QStringList();
	for (const auto &tag : rawTags.mid(0, kMaxNameTags)) {
		tags.push_back(u"#%1"_q.arg(tag));
	}
	const auto assembled = [&](const QString &blob, int tagCount) {
		auto segments = QStringList{ rest };
		if (!blob.isEmpty()) {
			segments.push_back(blob);
		}
		if (tagCount > 0) {
			segments.push_back(tags.mid(0, tagCount).join(u' '));
		}
		return segments.join(u" - "_q) + ext;
	};
	auto tagCount = int(tags.size());
	while (tagCount > 0
		&& assembled(QString(), tagCount).size() > limit) {
		--tagCount;
	}
	auto fixed = assembled(QString(), tagCount);
	if (fixed.size() > limit) {
		const auto keep = limit - ext.size() - 1;
		if (keep < 4) {
			return {};
		}
		rest = LeftAtCodePoint(rest, keep).trimmed();
		fixed = assembled(QString(), tagCount);
	}
	auto blob = parts.title;
	if (!blob.isEmpty()) {
		const auto budget = limit - fixed.size() - int(u" - "_q.size());
		blob = (budget >= 2) ? LeftAtCodePoint(blob, budget) : QString();
		while (!blob.isEmpty()
			&& (blob.endsWith(u' ')
				|| blob.endsWith(u'-')
				|| blob.endsWith(u'.'))) {
			blob.chop(1);
		}
		while (!blob.isEmpty()
			&& (blob.startsWith(u' ')
				|| blob.startsWith(u'-')
				|| blob.startsWith(u'.'))) {
			blob.remove(0, 1);
		}
	}
	const auto result = assembled(blob, tagCount);
	return (result == original) ? QString() : result;
}

[[nodiscard]] QString CleanRepairName(const QString &raw, int limit) {
	auto name = CleanSaveNameText(SqueezeSpaces(raw));
	if (name.isEmpty()) {
		return {};
	}
	const auto dot = name.lastIndexOf(u'.');
	auto stem = (dot > 0) ? name.left(dot) : name;
	auto ext = (dot > 0) ? name.mid(dot) : QString();
	if (IsReservedWindowsName(stem)) {
		stem = u"_"_q + stem;
	}
	if (stem.size() + ext.size() > limit) {
		const auto keep = limit - int(ext.size());
		if (keep < 4) {
			return {};
		}
		stem = LeftAtCodePoint(stem, keep).trimmed();
		while (!stem.isEmpty()
			&& (stem.endsWith(u' ') || stem.endsWith(u'.'))) {
			stem.chop(1);
		}
	}
	return stem.isEmpty() ? QString() : stem + ext;
}

[[nodiscard]] QString ExtendedPathForm(const QString &path) {
	const auto native = QDir::toNativeSeparators(
		QFileInfo(path).absoluteFilePath());
	if (native.startsWith(u"\\\\?\\"_q)) {
		return native;
	}
	if (native.startsWith(u"\\\\"_q)) {
		return u"\\\\?\\UNC\\"_q + native.mid(2);
	}
	return u"\\\\?\\"_q + native;
}

[[nodiscard]] bool RenameSavePath(const QString &from, const QString &to) {
	if (QFile::rename(from, to)) {
		return true;
	}
#ifdef Q_OS_WIN
	// WHY: legacy names over MAX_PATH or with lone surrogates only move through the NT namespace.
	return MoveFileExW(
		reinterpret_cast<const wchar_t*>(ExtendedPathForm(from).utf16()),
		reinterpret_cast<const wchar_t*>(ExtendedPathForm(to).utf16()),
		0) != FALSE;
#else // Q_OS_WIN
	return false;
#endif // Q_OS_WIN
}

[[nodiscard]] bool SavePathExists(const QString &path) {
	if (QFileInfo::exists(path)) {
		return true;
	}
#ifdef Q_OS_WIN
	return GetFileAttributesW(
		reinterpret_cast<const wchar_t*>(ExtendedPathForm(path).utf16())
	) != INVALID_FILE_ATTRIBUTES;
#else // Q_OS_WIN
	return false;
#endif // Q_OS_WIN
}

[[nodiscard]] bool SavePathIsFile(const QString &path) {
	const auto info = QFileInfo(path);
	if (info.exists()) {
		return info.isFile();
	}
#ifdef Q_OS_WIN
	const auto attributes = GetFileAttributesW(
		reinterpret_cast<const wchar_t*>(ExtendedPathForm(path).utf16()));
	return attributes != INVALID_FILE_ATTRIBUTES
		&& !(attributes & FILE_ATTRIBUTE_DIRECTORY);
#else // Q_OS_WIN
	return false;
#endif // Q_OS_WIN
}

[[nodiscard]] bool PathIsUnaddressable(const QString &path) {
	for (auto i = 0; i < path.size(); ++i) {
		const auto ch = path.at(i);
		if (ch.isHighSurrogate()) {
			if (i + 1 >= path.size() || !path.at(i + 1).isLowSurrogate()) {
				return true;
			}
			++i;
		} else if (ch.isLowSurrogate()) {
			return true;
		}
	}
	const auto name = QFileInfo(path).fileName();
	return path.size() > kMaxWinPath - 1
		|| name.endsWith(u' ')
		|| name.endsWith(u'.')
		|| IsReservedWindowsName(name);
}

[[nodiscard]] QString UniqueRepairTarget(
		const QFileInfo &info,
		const QString &candidate) {
	const auto dir = info.dir();
	const auto dot = candidate.lastIndexOf(u'.');
	auto stem = (dot > 0) ? candidate.left(dot) : candidate;
	const auto ext = (dot > 0) ? candidate.mid(dot) : QString();
	auto target = dir.filePath(candidate);
	const auto room = kMaxWinPath - dir.path().size() - 1;
	for (auto i = 2; SavePathExists(target) && i < kAugmentedNameTries; ++i) {
		const auto suffix = u" (%1)"_q.arg(i);
		const auto stemRoom = room - suffix.size() - ext.size();
		if (stemRoom < 1) {
			break;
		}
		stem = LeftAtCodePoint(stem, stemRoom).trimmed();
		target = dir.filePath(stem + suffix + ext);
	}
	return target;
}

[[nodiscard]] QString UniqueAugmentedTarget(
		const QFileInfo &info,
		const QString &candidate) {
	const auto dir = info.dir();
	const auto dot = candidate.lastIndexOf(u'.');
	auto stem = (dot > 0) ? candidate.left(dot) : candidate;
	const auto ext = (dot > 0) ? candidate.mid(dot) : QString();
	auto target = dir.filePath(candidate);
	// WHY: " (2)" pushes the name past the candidate's budget; the stem pays for it.
	const auto room = kMaxWinPath - dir.path().size() - 1;
	for (auto i = 2; QFileInfo::exists(target) && i < kAugmentedNameTries; ++i) {
		const auto suffix = u" (%1)"_q.arg(i);
		const auto stemRoom = room - suffix.size() - ext.size();
		if (stemRoom < 1) {
			break;
		}
		stem = LeftAtCodePoint(stem, stemRoom).trimmed();
		target = dir.filePath(stem + suffix + ext);
	}
	return target;
}

[[nodiscard]] QString MaybeAugmentedSavePath(
		const QString &savedPath,
		not_null<DocumentData*> document,
		HistoryItem *item) {
	if (!item || !item->isRegular()) {
		LogFailure(u"augment %1 skipped: no source item"_q.arg(
			QFileInfo(savedPath).fileName()));
		return savedPath;
	}
	const auto info = QFileInfo(savedPath);
	const auto original = info.fileName();
	const auto parts = AugmentNameParts(item);
	const auto candidate = BuildAugmentedName(
		original,
		parts,
		NameLimitForDir(info.dir().path()),
		true);
	if (candidate.isEmpty()) {
		LogFailure(u"augment %1 skipped: nothing to add"_q.arg(original));
		return savedPath;
	}
	const auto target = UniqueAugmentedTarget(info, candidate);
	if (target == savedPath) {
		return savedPath;
	}
	if (!QFile::rename(savedPath, target)) {
		LogFailure(u"failed to rename saved file to %1"_q.arg(target));
		ShowToastText(tr::lng_sexcat_rename_failed(tr::now, lt_path, target));
		return savedPath;
	}
	if (document->filepath() == savedPath) {
		document->setLocation(Core::FileLocation(target));
		document->session().local().writeFileLocation(
			document->mediaKey(),
			Core::FileLocation(target));
	}
	LogFailure(u"save name augmented: %1 -> %2"_q.arg(original, target));
	return target;
}

// Shared captioned-name builder; empty when the rules don't apply.
// WHY: all write-point callers land here, so a failing guard is logged
// once with its exact reason.
[[nodiscard]] QString BuildCaptionedNameFor(
		not_null<DocumentData*> document,
		const QString &original,
		FullMsgId contextId,
		int limit) {
	auto item = contextId
		? document->owner().message(contextId)
		: nullptr;
	if (!item || !item->isRegular()) {
		const auto i = PendingMap().find(document.get());
		if (i != end(PendingMap())) {
			item = document->owner().message(i->second.contextId);
		}
	}
	if (!Enabled()) {
		LogFailure(u"augment %1 skipped: disabled"_q.arg(original));
		return {};
	}
	if (!item || !item->isRegular()) {
		LogFailure(u"augment %1 skipped: no source item"_q.arg(original));
		return {};
	}
	const auto parts = AugmentNameParts(item);
	const auto candidate = BuildAugmentedName(original, parts, limit, true);
	if (candidate.isEmpty()) {
		LogFailure(u"augment %1 skipped: nothing to add"_q.arg(original));
	}
	return candidate;
}

void HandleLoadedDownload(not_null<const Data::DownloadedId*> id) {
	if (id->object && id->object->document) {
		Ayu::SexCat::RememberDownloadedDocument(id->object->document);
	}
	if (!Enabled()) {
		return;
	}
	auto path = id->path;
	if (id->object && id->object->document) {
		path = MaybeAugmentedSavePath(
			path,
			id->object->document,
			id->object->item.get());
	}
	const auto info = QFileInfo(path);
	if (path.isEmpty() || !info.exists() || info.isDir()) {
		return;
	}
	if (!Database::instance().Enabled()) {
		LogFailure(u"database unavailable, download not recorded: "_q + path);
		return;
	}
	auto existingRowId = int64(0);
	if (const auto hit = Database::instance().FindByPath(path, id->size)) {
		if (hit->sha256.size() == 32) {
			return;
		}
		// an unhashed row on this path is hashed in place, not duplicated
		existingRowId = hit->id;
	}
	auto origin = SourceOrigin{};
	if (const auto item = id->object ? id->object->item.get() : nullptr) {
		// Restored downloads carry generated items, not a real source.
		if (item->isRegular()) {
			origin = OriginFromItem(item, {});
		}
	}
	ResolveHashAndPersist(
		path,
		id->size,
		std::move(origin),
		false,
		existingRowId);
}

} // namespace

// Q50: save-as entry breadcrumb. Every dialog entry reports itself once
// with the context message and the hook state, so a silent failure is
// always visible in the log and on screen.
void ReportSaveEntry(const QString &where, FullMsgId contextId) {
	const auto ctx = contextId
		? u"msg%1"_q.arg(QString::number(contextId.msg.bare))
		: u"none"_q;
	const auto enabled = Enabled();
	LogFailure(u"save entry: %1 ctx=%2 enabled=%3"_q.arg(
		where,
		ctx,
		enabled ? u"1"_q : u"0"_q));
	ShowToastText(
		u"sexcat %1 (%2%3)"_q.arg(
			where,
			ctx,
			enabled ? QString() : u", hook off"_q));
}

bool ShouldSkipDuplicateDownload(
		not_null<DocumentData*> document,
		const QString &toFile,
		FullMsgId contextId) {
	EnsureDownloadListener();
	if (!Enabled()
		|| !Database::instance().Enabled()
		|| toFile.isEmpty()) {
		return false;
	}
	const auto hit = FindRecordedForDocument(document, toFile, contextId);
	if (hit) {
		LogFailure(u"skipping duplicate download, already in library: "_q + toFile);
		return true;
	}
	// Q80: record the (peer, msg, attach) position at download start,
	// so the next download of the same position dedups before any sha.
	if (const auto i = PendingMap().find(document.get()); i != end(PendingMap())) {
		const auto item = document->owner().message(i->second.contextId);
		if (item && item->isRegular()) {
			const auto origin = OriginFromItem(item, i->second.sourceTags);
			Database::instance().RecordPendingPosition(
				SourceEntryForPending(origin, document->size));
		}
	}
	return false;
}

QString RecordedDocumentPath(
		not_null<DocumentData*> document,
		FullMsgId contextId) {
	if (!Enabled() || !Database::instance().Enabled()) {
		return {};
	}
	const auto item = contextId
		? document->owner().message(contextId)
		: nullptr;
	if (!item || !item->isRegular()) {
		return {};
	}
	const auto peer = item->history()->peer;
	if (!peer) {
		return {};
	}
	const auto hit = Database::instance().FindSavedSource(
		peer->id,
		item->id,
		ResolveAttachIndex(item),
		document->size);
	if (!hit || !QFileInfo::exists(hit->saved_path)) {
		return {};
	}
	return hit->saved_path;
}

bool HasRecordedSource(
		not_null<DocumentData*> document,
		FullMsgId contextId) {
	if (!Enabled() || !Database::instance().Enabled()) {
		return false;
	}
	const auto item = contextId
		? document->owner().message(contextId)
		: nullptr;
	if (!item || !item->isRegular()) {
		return false;
	}
	const auto peer = item->history()->peer;
	if (!peer) {
		return false;
	}
	return Database::instance().FindSavedSource(
		peer->id,
		item->id,
		ResolveAttachIndex(item),
		document->size).has_value();
}

QString CanonicalOpenPath(
		not_null<DocumentData*> document,
		FullMsgId contextId) {
	const auto current = document->filepath(true);
	if (!current.isEmpty() && QFileInfo::exists(current)) {
		return current;
	}
	// Q10: PotPlayer titles the path we hand it; the library has the current name.
	const auto recorded = RecordedDocumentPath(document, contextId);
	return recorded.isEmpty() ? current : recorded;
}

bool ShouldTrackDownloadHash() {
	return Enabled() && Database::instance().Enabled();
}

void NoteDownloadedSha(const QString &path, const QByteArray &sha256) {
	if (!Enabled() || path.isEmpty() || sha256.size() != 32) {
		return;
	}
	auto &map = DownloadedShaMap();
	while (map.size() >= size_t(kMaxDownloadedShas)) {
		map.erase(map.begin());
	}
	map.insert_or_assign(path, sha256);
}

void RecordSaveAttempt(
		const QString &savedPath,
		not_null<DocumentData*> document,
		FullMsgId contextId,
		int attachIndex,
		const QStringList &sourceTags) {
	EnsureDownloadListener();
	Ayu::SexCat::RememberDownloadedDocument(document);
	if (!Enabled()) {
		return;
	}
	const auto info = QFileInfo(savedPath);
	if (savedPath.isEmpty() || !info.exists() || info.isDir()) {
		return;
	}
	const auto item = contextId
		? document->owner().message(contextId)
		: nullptr;
	const auto path = MaybeAugmentedSavePath(savedPath, document, item);
	auto origin = OriginFromItem(item, sourceTags, attachIndex);
	if (!Database::instance().Enabled()) {
		LogFailure(u"database unavailable, save not recorded: "_q + path);
		return;
	}
	ResolveHashAndPersist(path, info.size(), std::move(origin), true);
}

void RecordPhotoSaveAttempt(
		const QString &savedPath,
		not_null<PhotoData*> photo,
		FullMsgId contextId,
		int attachIndex,
		const QStringList &sourceTags) {
	EnsureDownloadListener();
	if (!Enabled()) {
		return;
	}
	const auto info = QFileInfo(savedPath);
	if (savedPath.isEmpty() || !info.exists() || info.isDir()) {
		LogFailure(u"photo save skipped: missing file %1"_q.arg(savedPath));
		return;
	}
	const auto item = contextId
		? photo->owner().message(contextId)
		: nullptr;
	auto path = savedPath;
	const auto parts = item ? AugmentNameParts(item) : NameParts{};
	const auto candidate = BuildAugmentedName(
		info.fileName(),
		parts,
		NameLimitForDir(info.dir().path()),
		false);
	if (candidate.isEmpty()) {
		LogFailure(u"photo %1 skipped: %2 (ctx %3)"_q.arg(
			info.fileName(),
			item ? u"nothing to add"_q : u"no source item"_q,
			QString::number(contextId.msg.bare)));
	} else {
		const auto target = UniqueAugmentedTarget(info, candidate);
		if (target != savedPath) {
			if (QFile::rename(savedPath, target)) {
				path = target;
				LogFailure(u"photo name augmented: %1 -> %2"_q.arg(
					info.fileName(),
					target));
			} else {
				LogFailure(u"failed to rename saved photo to %1"_q.arg(target));
			}
		}
	}
	auto origin = OriginFromItem(item, sourceTags, attachIndex);
	if (!Database::instance().Enabled()) {
		LogFailure(u"database unavailable, photo save not recorded: "_q + path);
		return;
	}
	ResolveHashAndPersist(path, info.size(), std::move(origin), true);
}

void MarkDocumentSaveAs(
		not_null<DocumentData*> document,
		FullMsgId contextId,
		const QStringList &sourceTags) {
	auto &map = PendingMap();
	while (map.size() >= size_t(kPendingSaveAsMax)) {
		map.erase(map.begin());
	}
	map[document.get()] = PendingSaveAs{ contextId, sourceTags };
}

void NotifyDocumentSaved(
		const QString &savedPath,
		not_null<DocumentData*> document) {
	const auto i = PendingMap().find(document.get());
	if (i == end(PendingMap())) {
		return;
	}
	const auto contextId = i->second.contextId;
	const auto sourceTags = i->second.sourceTags;
	PendingMap().erase(i);
	if (savedPath.isEmpty()) {
		return;
	}
	RecordSaveAttempt(savedPath, document, contextId, 0, sourceTags);
}

void ForgetDoctrineSaveAs(not_null<DocumentData*> document, bool completed) {
	// WHY: a cancelled download must not leave its download-start
	// marker behind, or every later download of that position is
	// deduped into nothing.
	if (completed) {
		// Q3: the async NotifyDocumentSaved queued by finishLoad still
		// owns this marker; dropping it here deletes the pending history
		// row before the save is ever recorded.
		return;
	}
	if (const auto i = PendingMap().find(document.get());
		i != end(PendingMap())) {
		const auto item = document->owner().message(i->second.contextId);
		if (item && item->isRegular()) {
			const auto origin = OriginFromItem(item, i->second.sourceTags);
			Database::instance().DropPendingPosition(
				SourceEntryForPending(origin, document->size));
		}
	}
	PendingMap().erase(document.get());
}

// WHY: unhashed rows are the pending-hash marker; rehashing them on
// the first save/download event recovers a queue lost to an exit.
void RehashPendingRows() {
	static bool done = false;
	if (done) {
		return;
	}
	done = true;
	for (const auto &entry
		: Database::instance().LookupUnhashed(kMaxPendingRehashRows)) {
		const auto info = QFileInfo(entry.saved_path);
		if (!info.isFile()) {
			continue;
		}
		// WHY: a pending download row points at a file still being
		// written; hashing it would pin a partial sha.
		if (entry.file_size > 0 && info.size() != entry.file_size) {
			continue;
		}
		HashStore::HashFileAsync(
			entry.saved_path,
			[=, path = entry.saved_path, origin = SourceOrigin{
				.peerId = entry.src_peer_id,
				.msgId = entry.src_msg_id,
				.title = entry.src_title,
				.tag = entry.src_tag,
				.tags = Database::instance().SourceTags(entry.id),
				.attach = entry.src_attach,
			}](QByteArray sha256) mutable {
				FinishHashedRecord(
					entry.id,
					path,
					std::move(origin),
					std::move(sha256));
			});
	}
}

void EnsureDownloadListener() {
	static bool subscribed = false;
	static rpl::lifetime lifetime;
	if (subscribed) {
		return;
	}
	subscribed = true;
	Core::App().downloadManager().loadedAdded(
	) | rpl::on_next([=](not_null<const Data::DownloadedId*> id) {
		RehashPendingRows();
		HandleLoadedDownload(id);
	}, lifetime);
	StartShellWatch();
	RelocateMissingEntries();
	RehashPendingRows();
}

QStringList SourceTagsForItem(HistoryItem *item) {
	return AugmentNameParts(item).tags;
}

// Q49: augmentation needs a non-empty name even without a server one.
QString FallbackDocumentName(not_null<DocumentData*> document) {
	auto name = document->filename();
	if (!name.isEmpty()) {
		return name;
	}
	const auto mimeType = Core::MimeTypeForName(document->mimeString());
	const auto patterns = mimeType.globPatterns();
	auto ext = patterns.isEmpty() ? QString() : patterns.front();
	ext.replace(u'*', QString());
	return ext.isEmpty()
		? QString::number(document->id)
		: QString::number(document->id) + ext;
}

QString AugmentedPhotoSavePath(
		const QString &dir,
		int index,
		HistoryItem *item) {
	const auto base = u"photo_%1.jpg"_q.arg(index);
	const auto parts = item ? AugmentNameParts(item) : NameParts{};
	const auto candidate = BuildAugmentedName(
		base,
		parts,
		NameLimitForDir(dir),
		false);
	if (candidate.isEmpty()) {
		return QDir(dir).filePath(base);
	}
	return UniqueAugmentedTarget(
		QFileInfo(QDir(dir).filePath(base)),
		candidate);
}

QString AugmentedDocumentName(
		not_null<DocumentData*> document,
		FullMsgId contextId) {
	return BuildCaptionedNameFor(
		document,
		document->filename(),
		contextId,
		kMaxDialogTitleNameLength);
}

// Q49: photo save dialogs prefill the captioned name like documents do.
QString AugmentedPhotoSaveAsName(
		not_null<PhotoData*> photo,
		FullMsgId contextId,
		const QString &baseName) {
	if (!Enabled()) {
		LogFailure(u"photo %1 skipped: disabled"_q.arg(baseName));
		return baseName;
	}
	const auto item = contextId
		? photo->owner().message(contextId)
		: nullptr;
	if (!item || !item->isRegular()) {
		LogFailure(u"photo %1 skipped: no source item (ctx %2)"_q.arg(
			baseName,
			QString::number(contextId.msg.bare)));
		return baseName;
	}
	const auto candidate = BuildAugmentedName(
		baseName,
		AugmentNameParts(item),
		kMaxDialogTitleNameLength,
		true);
	if (candidate.isEmpty()) {
		LogFailure(u"photo %1 skipped: nothing to add"_q.arg(baseName));
	}
	return candidate.isEmpty() ? baseName : candidate;
}

QString AdjustDocumentSaveTarget(
		const QString &targetPath,
		not_null<DocumentData*> document,
		FullMsgId contextId) {
	if (targetPath.isEmpty()) {
		return targetPath;
	}
	const auto info = QFileInfo(targetPath);
	const auto base = info.fileName().isEmpty()
		? QFileInfo(QDir(targetPath).filePath(FallbackDocumentName(document)))
		: info;
	const auto candidate = BuildCaptionedNameFor(
		document,
		base.fileName(),
		contextId,
		NameLimitForDir(base.dir().path()));
	if (candidate.isEmpty()) {
		return targetPath;
	}
	const auto target = UniqueAugmentedTarget(base, candidate);
	LogFailure(u"save target augmented: %1 -> %2"_q.arg(
		base.fileName(),
		target));
	return target;
}

// WHY: a skipped re-download leaves the previously saved file where it
// was — under an old bare name from earlier builds. Rename it in place
// and relink the row, so "already saved" also means "correctly named".
[[nodiscard]] QString HealSkippedDuplicate(
		not_null<DocumentData*> document,
		const QString &toFile,
		FullMsgId contextId = {}) {
	const auto hit = FindRecordedForDocument(document, toFile, contextId);
	if (!hit
		|| hit->saved_path.isEmpty()
		|| !QFileInfo::exists(hit->saved_path)) {
		return toFile;
	}
	auto item = document->owner().message(
		PeerId(uint64(hit->src_peer_id)),
		MsgId(hit->src_msg_id));
	if (!item || !item->isRegular()) {
		auto contextId = FullMsgId();
		if (const auto i = PendingMap().find(document.get());
			i != end(PendingMap())) {
			contextId = i->second.contextId;
		}
		item = contextId ? document->owner().message(contextId) : nullptr;
	}
	if (!item || !item->isRegular()) {
		LogFailure(u"duplicate heal skipped: no source item for "_q
			+ hit->saved_path);
		return toFile;
	}
	const auto renamed = MaybeAugmentedSavePath(
		hit->saved_path,
		document,
		item);
	if (renamed != hit->saved_path) {
		Database::instance().Relink(hit->id, renamed);
	}
	return renamed;
}

void NotifyDuplicateSkipped(
		const QString &toFile,
		not_null<DocumentData*> document,
		FullMsgId contextId) {
	LogFailure(u"duplicate download skipped: "_q + toFile);
	if (!Enabled()) {
		return;
	}
	const auto healed = HealSkippedDuplicate(document, toFile, contextId);
	// Q6: point the unloaded doc at the recorded copy; next click opens.
	if (healed != toFile
		&& !healed.isEmpty()
		&& !document->location(true).check()) {
		document->setLocation(Core::FileLocation(healed));
		document->session().local().writeFileLocation(
			document->mediaKey(),
			Core::FileLocation(healed));
		document->owner().requestDocumentViewRepaint(document);
	}
	ShowToastText(tr::lng_sexcat_already_saved(
		tr::now,
		lt_path,
		healed));
}

// Retro-tag: hang already downloaded records of this message on a tag.
void ApplyRetroTag(
		not_null<Main::Session*> session,
		FullMsgId contextId,
		const QString &tag) {
	const auto item = session->data().message(contextId);
	const auto count = (item && item->isRegular())
		? Database::instance().RetagSource(
			item->history()->peer->id,
			item->id,
			tag)
		: 0;
	if (!count) {
		ShowToastText(u"No saved records for this message"_q);
		return;
	}
	Database::instance().RecordTag(tag);
	ShowSowTagToast(tag);
}

void AddRetroTagMenuActions(
		not_null<Ui::PopupMenu*> menu,
		HistoryItem *item) {
	if (!item || !item->isRegular()) {
		return;
	}
	const auto tags = Database::instance().TagSummaries(kMaxRetroTagChoices);
	if (tags.empty()) {
		return;
	}
	const auto session = &item->history()->session();
	const auto contextId = item->fullId();
	const auto anchor = menu->addAction(
		base::make_unique_q<Ui::Menu::Action>(
			menu->menu(),
			menu->menu()->st(),
			Ui::Menu::CreateAction(
				menu->menu().get(),
				u"Add to sow list"_q,
				nullptr),
			&st::menuIconDownload,
			&st::menuIconDownload));
	anchor->setMenu(new QMenu(menu->menu().get()));
	const auto sub = menu->ensureSubmenu(anchor, st::popupMenuWithIcons);
	for (const auto &summary : tags) {
		const auto tag = summary.tag;
		sub->addAction(
			u"#%1"_q.arg(tag),
			[=] { ApplyRetroTag(session, contextId, tag); },
			&st::menuIconDownload);
	}
}

void AddSowTagMenuActions(
		not_null<Ui::PopupMenu*> menu,
		HistoryItem *item,
		const QString &selectedText,
		const ClickHandlerPtr &link) {
	if (!Enabled() || !Database::instance().Enabled()) {
		return;
	}
	if (const auto selected = CleanSowTag(selectedText); !selected.isEmpty()) {
		menu->addAction(
			u"Save selected text to sow list"_q,
			[=] { SaveSowTag(selectedText); },
			&st::menuIconDownload);
	}
	// Q52.1: the hashtag under the cursor wins over the first one.
	const auto parts = AugmentNameParts(item);
	const auto cursorTag = TagFromLink(link);
	auto tags = parts.tags;
	if (!cursorTag.isEmpty() && !tags.contains(cursorTag)) {
		tags.push_front(cursorTag);
	}
	const auto direct = cursorTag.isEmpty()
		? (tags.isEmpty() ? QString() : tags.front())
		: cursorTag;
	if (!direct.isEmpty()) {
		menu->addAction(
			u"Save #%1 to sow list"_q.arg(direct),
			[=] { SaveSowTag(direct); },
			&st::menuIconDownload);
	}
	if (tags.size() > 1) {
		const auto anchor = menu->addAction(
			base::make_unique_q<Ui::Menu::Action>(
				menu->menu(),
				menu->menu()->st(),
				Ui::Menu::CreateAction(
					menu->menu().get(),
					u"Save hashtag to sow list"_q,
					nullptr),
				&st::menuIconDownload,
				&st::menuIconDownload));
		anchor->setMenu(new QMenu(menu->menu().get()));
		const auto sub = menu->ensureSubmenu(anchor, st::popupMenuWithIcons);
		for (const auto &tag : tags) {
			if (tag == direct) {
				continue;
			}
			sub->addAction(
				u"#%1"_q.arg(tag),
				[=] { SaveSowTag(tag); },
				&st::menuIconDownload);
		}
	}
	AddRetroTagMenuActions(menu, item);
}

RepairResult RepairAugmentedNames(const std::vector<int64> &ids) {
	constexpr auto kRepairScanLimit = 20000;
	auto result = RepairResult();
	if (!Enabled() || !Database::instance().Enabled()) {
		result.available = false;
		return result;
	}
	auto entries = Database::instance().Recent(kRepairScanLimit, {});
	if (!ids.empty()) {
		const auto wanted = std::set<int64>(ids.begin(), ids.end());
		auto selected = std::vector<Entry>();
		for (auto &entry : entries) {
			if (wanted.contains(entry.id)) {
				selected.push_back(std::move(entry));
			}
		}
		entries = std::move(selected);
	}
	const auto liveItem = [](int64 peerId, int64 msgId) -> HistoryItem* {
		for (const auto &account : Core::App().domain().orderedAccounts()) {
			const auto session = account->maybeSession();
			if (!session) {
				continue;
			}
			const auto item = session->data().message(
				PeerId(uint64(peerId)),
				MsgId(msgId));
			if (item && item->isRegular()) {
				return item;
			}
		}
		return nullptr;
	};
	for (const auto &entry : entries) {
		const auto path = entry.saved_path;
		if (path.isEmpty()) {
			++result.unchanged;
			continue;
		}
		if (!SavePathExists(path) || !SavePathIsFile(path)) {
			++result.missing;
			if (!ids.empty()) {
				LogFailure(u"repair skipped, missing: "_q + path);
			}
			continue;
		}
		const auto info = QFileInfo(path);
		const auto currentName = info.fileName();
		const auto legacy = currentName.startsWith(u'#');
		const auto broken = PathIsUnaddressable(path)
			|| CleanSaveNameText(SqueezeSpaces(currentName)) != currentName;
		const auto limit = NameLimitForDir(info.dir().path());
		const auto item = liveItem(entry.src_peer_id, entry.src_msg_id);
		const auto parts = item ? AugmentNameParts(item) : NameParts{};
		auto candidate = QString();
		auto branch = QString();
		const auto document = (item && item->media())
			? item->media()->document()
			: nullptr;
		if (document
			&& !document->filename().isEmpty()
			&& (entry.file_size <= 0
				|| uint64(document->size) == uint64(entry.file_size))) {
			candidate = BuildAugmentedName(
				document->filename(),
				parts,
				limit,
				true);
			if (!candidate.isEmpty()) {
				branch = u"doc"_q;
			}
		}
		if (candidate.isEmpty() && legacy) {
			candidate = BuildLegacyRebuildName(
				currentName,
				parts,
				limit,
				true);
			if (!candidate.isEmpty()) {
				branch = u"legacy"_q;
			}
		}
		if (broken && (candidate.isEmpty() || candidate == currentName)) {
			const auto cleaned = CleanRepairName(currentName, limit);
			if (!cleaned.isEmpty() && cleaned != currentName) {
				candidate = cleaned;
				branch = u"clean"_q;
			}
		}
		if (candidate.isEmpty()
			|| candidate == currentName
			|| (candidate.startsWith(u'#') && !broken)) {
			++result.unchanged;
			continue;
		}
		const auto target = UniqueRepairTarget(info, candidate);
		if (target.isEmpty() || target == path) {
			++result.unchanged;
			continue;
		}
		if (!RenameSavePath(path, target)) {
			LogFailure(u"repair rename failed: %1 -> %2"_q.arg(path, target));
			++result.failed;
			continue;
		}
		if (!Database::instance().Relink(entry.id, target)) {
			const auto rolledBack = RenameSavePath(target, path);
			LogFailure(u"repair relink failed: %1 (rollback %2)"_q.arg(
				path,
				rolledBack ? u"ok"_q : u"failed"_q));
			++result.failed;
			continue;
		}
		const auto oldSidecar = path + u".sexcat.json"_q;
		const auto newSidecar = target + u".sexcat.json"_q;
		if (SavePathExists(oldSidecar)
			&& !SavePathExists(newSidecar)
			&& !RenameSavePath(oldSidecar, newSidecar)) {
			LogFailure(u"repair sidecar failed: "_q + oldSidecar);
		}
		if (entry.sha256.size() == 32 && !SavePathExists(newSidecar)) {
			HashStore::WriteAds(
				target,
				entry.sha256,
				PeerId(uint64(entry.src_peer_id)),
				MsgId(entry.src_msg_id));
		}
		LogFailure(u"repair: %1 -> %2 (%3)"_q.arg(path, target, branch));
		++result.repaired;
	}
	return result;
}

} // namespace SexCat

namespace Ayu::SexCat {

namespace {

constexpr auto kMaxDownloadedDocumentIds = 8192;

std::set<DocumentId> &DownloadedDocumentIds() {
	static std::set<DocumentId> result;
	return result;
}

} // namespace

// WHY: DocumentData objects can be recreated mid-session while the
// file stays on disk, so ids are tracked instead of object pointers.
void RememberDownloadedDocument(not_null<const DocumentData*> document) {
	auto &ids = DownloadedDocumentIds();
	while (ids.size() >= size_t(kMaxDownloadedDocumentIds)) {
		ids.erase(ids.begin());
	}
	ids.insert(document->id);
}

bool IsDownloadedDocument(not_null<const DocumentData*> document) {
	return DownloadedDocumentIds().contains(document->id);
}

} // namespace Ayu::SexCat
