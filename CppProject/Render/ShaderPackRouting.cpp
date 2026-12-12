#include "ShaderPackRouting.hpp"

#include <QRegularExpression>
#include <QSet>
#include <QStringList>

namespace CppProject
{
	int ShaderPackRouting::FindAttachment(const QString& samplerName)
	{
		const QStringList legacyNames = {"gcolor", "gdepth", "gnormal", "composite", "gaux1", "gaux2", "gaux3", "gaux4"};
		if (samplerName == "miPackTexture" || samplerName == "texture")
		{
			return 0;
		}
		if (samplerName.startsWith("colortex"))
		{
			static const QRegularExpression decimalIndex("^colortex([0-9]+)$");
			QRegularExpressionMatch match = decimalIndex.match(samplerName);
			bool hasValidIndex = false;
			int index = match.captured(1).toInt(&hasValidIndex);
			return match.hasMatch() && hasValidIndex && index < AttachmentCount ? index : -1;
		}
		return legacyNames.indexOf(samplerName);
	}

	QVector<int> ShaderPackRouting::SelectFlips(const QVector<int>& outputs, const QHash<int, bool>& overrides)
	{
		QVector<int> flips;
		for (int attachmentIndex = 0; attachmentIndex < AttachmentCount; attachmentIndex++)
		{
			bool hasFlip = overrides.value(attachmentIndex, outputs.contains(attachmentIndex));
			if (hasFlip)
			{
				flips.append(attachmentIndex);
			}
		}
		return flips;
	}

	ShaderPackRouteCandidate ShaderPackRouting::Parse(const QString& directive, const QString& value)
	{
		ShaderPackRouteCandidate candidate;
		QStringList targetNames;
		QString trimmedValue = value.trimmed();
		if (directive == "DRAWBUFFERS")
		{
			for (const QChar& targetName : trimmedValue)
			{
				targetNames.append(QString(targetName));
			}
		}
		else
		{
			targetNames = trimmedValue.split(',');
		}

		QSet<int> writtenAttachments;
		for (const QString& targetName : targetNames)
		{
			if (targetName == "N")
			{
				candidate.attachments.append(-1);
				continue;
			}

			// Reject signs, whitespace, empty fields, and nondecimal attachment names.
			static const QRegularExpression decimalIndex("^[0-9]+$");
			bool hasValidIndex = false;
			int attachmentIndex = targetName.toInt(&hasValidIndex);
			bool isDecimalIndex = decimalIndex.match(targetName).hasMatch();
			if (!isDecimalIndex || !hasValidIndex || attachmentIndex >= AttachmentCount)
			{
				candidate.error = "Invalid " + directive + " attachment: " + targetName;
				return candidate;
			}
			if (writtenAttachments.contains(attachmentIndex))
			{
				candidate.error = "Duplicate " + directive + " attachment: " + targetName;
				return candidate;
			}
			writtenAttachments.insert(attachmentIndex);
			candidate.attachments.append(attachmentIndex);
		}
		if (candidate.attachments.isEmpty())
		{
			candidate.error = "Empty " + directive + " declaration.";
		}
		return candidate;
	}

	QVector<ShaderPackRouteCandidate> ShaderPackRouting::Instrument(QString& fragmentSource)
	{
		QVector<ShaderPackRouteCandidate> candidates;
		QStringList sourceLines = fragmentSource.split('\n');
		// Match standalone OptiFine property comments, including comments inside main().
		static const QRegularExpression routeComment(
			"^\\s*/\\*\\s*(DRAWBUFFERS|RENDERTARGETS)\\s*:\\s*(.*?)\\s*\\*/\\s*$");
		for (QString& sourceLine : sourceLines)
		{
			QRegularExpressionMatch match = routeComment.match(sourceLine);
			if (!match.hasMatch())
			{
				continue;
			}
			ShaderPackRouteCandidate candidate = Parse(match.captured(1), match.captured(2));
			candidate.uniformName = "miPackRouteProbe" + QString::number(candidates.size());
			candidates.append(candidate);
			sourceLine = "#undef miPackActiveRoute\n#define miPackActiveRoute " + candidate.uniformName;
		}
		if (candidates.isEmpty())
		{
			return candidates;
		}

		QString instrumentedSource = sourceLines.join('\n');
		static const QRegularExpression mainDeclaration("\\bvoid\\s+main\\s*\\(\\s*(?:void\\s*)?\\)");
		instrumentedSource.replace(mainDeclaration, "void miPackOriginalMain()");
		QString probeHeader = "#define miPackActiveRoute false\n";
		for (const ShaderPackRouteCandidate& candidate : candidates)
		{
			probeHeader += "uniform bool " + candidate.uniformName + ";\n";
		}
		// Only the last active directive's uniform survives linking. All probes default to
		// false, so this branch preserves rendered pixels while exposing driver preprocessing.
		QString probeMain = "\nvoid main()\n{\n\tmiPackOriginalMain();\n"
			"\tif (miPackActiveRoute)\n\t{\n\t\tdiscard;\n\t}\n}\n";
		fragmentSource = probeHeader + instrumentedSource + probeMain;
		return candidates;
	}

	ShaderPackAttachmentState::ShaderPackAttachmentState()
		: readBanks(ShaderPackRouting::AttachmentCount, -1)
	{
	}

	int ShaderPackAttachmentState::GetReadBank(int attachmentIndex) const
	{
		return readBanks.value(attachmentIndex, -1);
	}

	int ShaderPackAttachmentState::GetWriteBank(int attachmentIndex) const
	{
		return GetReadBank(attachmentIndex) == 0 ? 1 : 0;
	}

	void ShaderPackAttachmentState::CommitWrites(const QVector<int>& attachments)
	{
		for (int attachmentIndex : attachments)
		{
			if (attachmentIndex >= 0 && attachmentIndex < readBanks.size())
			{
				readBanks[attachmentIndex] = GetWriteBank(attachmentIndex);
			}
		}
	}
}
