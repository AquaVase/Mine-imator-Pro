#pragma once

#include <QString>
#include <QVector>
#include <QHash>

namespace CppProject
{
	// One possible output route, selected by the GLSL driver's conditional preprocessor.
	struct ShaderPackRouteCandidate
	{
		QString uniformName;
		QVector<int> attachments;
		QString error;
	};

	// Adds inactive-by-default probes so routing uses exactly the compiled GLSL branch.
	struct ShaderPackRouting
	{
		static constexpr int AttachmentCount = 16;

		// Instruments expanded fragment GLSL in place; returns its candidate output routes.
		static QVector<ShaderPackRouteCandidate> Instrument(QString& fragmentSource);

		// Parses a directive into logical attachment indices (-1 means disabled), or an error.
		static ShaderPackRouteCandidate Parse(const QString& directive, const QString& value);

		// Resolves default output flips plus explicit true/false overrides, including unwritten slots.
		static QVector<int> SelectFlips(const QVector<int>& outputs, const QHash<int, bool>& overrides);

		// Returns a logical attachment index for modern/legacy sampler names, or -1 for other inputs.
		static int FindAttachment(const QString& samplerName);
	};

	// Tracks a separate read bank for each logical attachment across composite passes.
	struct ShaderPackAttachmentState
	{
		// Starts with no composite writes; initial scene/clear textures remain caller-owned.
		ShaderPackAttachmentState();
		// Returns the current read bank, or -1 when the initial texture must be sampled.
		int GetReadBank(int attachmentIndex) const;
		// Returns the opposite bank so a pass never reads the texture it writes.
		int GetWriteBank(int attachmentIndex) const;
		// Publishes completed writes only for enabled attachments; untouched banks persist.
		void CommitWrites(const QVector<int>& attachments);

	private:
		QVector<int> readBanks;
	};
}
