// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#pragma once

#include "data/data_msg_id.h"

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <optional>
#include <vector>

#include <rpl/event_stream.h>

namespace SexCat {

struct Entry {
	int64 id = 0;
	QByteArray sha256;
	QString file_name;
	QString saved_path;
	int64 file_size = 0;
	int64 src_peer_id = 0; // PeerId bits packed like tdesktop PeerId::value
	int64 src_msg_id = 0;
	int64 src_group_id = 0;
	int64 deleted_at = 0;
	QString src_title;
	QString src_tag;
	int src_attach = 0;
	int64 saved_at = 0;
};

struct Filter {
	std::optional<int64> src_peer_id;
	QString src_tag;
	QString search;
};

struct TagSummary {
	QString tag;
	int count = 0;
	int64 total_size = 0;
};

class Database final {
public:
	static Database &instance();

	Database(const Database &other) = delete;
	Database &operator=(const Database &other) = delete;

	[[nodiscard]] int64 RecordSaved(Entry entry);
	bool UpdateRowSha(int64 id, const QByteArray &sha256);
	[[nodiscard]] bool UpdateRecordGroup(int64 id, int64 groupId);
	bool DropUnhashedRecord(int64 id);
	[[nodiscard]] std::vector<Entry> LookupUnhashed(int limit);
	[[nodiscard]] std::vector<Entry> LookupByHash(QByteArray sha256);
	bool BackfillSourceByHash(
		const QByteArray &sha256,
		const Entry &source);
	[[nodiscard]] std::vector<Entry> LookupBySource(PeerId peer, MsgId msg);
	[[nodiscard]] std::optional<Entry> FindByPath(
		const QString &savedPath,
		int64 fileSize);
	[[nodiscard]] std::optional<Entry> LookupByPath(const QString &savedPath);
	[[nodiscard]] std::optional<Entry> FindSavedSource(
		PeerId peer,
		MsgId msg,
		int attach,
		int64 fileSize);
	// Q80: pending rows are written at download start and match the
	// (peer, msg, attach) position before any sha exists.
	int64 RecordPendingPosition(const Entry &source);
	[[nodiscard]] int64 ConsumePendingPosition(
		const Entry &source,
		const QString &savedPath);
	void DropPendingPosition(const Entry &source);
	[[nodiscard]] std::vector<Entry> LookupByPathPrefix(const QString &prefix);
	bool Relink(int64 id, const QString &newPath);
	[[nodiscard]] std::vector<Entry> Recent(
		int limit,
		Filter filter = {},
		int offset = 0,
		bool trashed = false);
	[[nodiscard]] std::vector<Entry> RecentDeleted(
		int limit,
		Filter filter = {},
		int offset = 0);
	[[nodiscard]] int TrashRecords(const std::vector<int64> &ids);
	[[nodiscard]] int RestoreRecords(const std::vector<int64> &ids);
	bool RecordTag(const QString &tag);
	void ReplaceSourceTags(int64 sourceId, const QStringList &tags);
	[[nodiscard]] QStringList SourceTags(int64 sourceId);
	[[nodiscard]] std::vector<TagSummary> TagSummaries(int limit);
	[[nodiscard]] bool RenameTag(const QString &from, const QString &to);
	[[nodiscard]] bool DeleteTag(const QString &tag);
	// Q1: blacklisted source tags blur chat media whose caption carries
	// one of them.
	bool AddBlockedTag(const QString &tag);
	bool RemoveBlockedTag(const QString &tag);
	[[nodiscard]] QStringList BlockedTags();
	// Returns the first blacklisted tag contained in the caption, or empty.
	[[nodiscard]] QString MatchedBlockedTag(const QString &caption);
	// Q81: drop one record by itself, siblings stay untouched.
	[[nodiscard]] int64 DropRecordByPath(const QString &savedPath);
	[[nodiscard]] bool DropRecordById(int64 id);
	// Q35: batch drop records together with their source tags.
	[[nodiscard]] bool DeleteRecords(const std::vector<int64> &ids);
	[[nodiscard]] int RetagSource(PeerId peer, MsgId msg, const QString &tag);

	[[nodiscard]] bool Enabled() const;
	[[nodiscard]] rpl::producer<Entry> newSaved() const;
	[[nodiscard]] rpl::producer<QString> blockedTagsChanged() const;

private:
	Database();
	~Database();

	void BackfillLegacySourceTags();
	void RepairPendingRows();

	rpl::event_stream<Entry> _newSaved;
	rpl::event_stream<QString> _blockedTagsChanged;
	bool _enabled = false;

};

// Q1: render-path entry point, feature-gated; see sexcat_database.cpp.
[[nodiscard]] QString MatchedBlockedTag(const QString &caption);

} // namespace SexCat
