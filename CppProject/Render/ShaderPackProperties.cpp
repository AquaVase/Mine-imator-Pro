#include "ShaderPackProperties.hpp"

#include "ShaderPack.hpp"
#include "ShaderPackRouting.hpp"

#include <QRegularExpression>
#include <QStringList>
#include <algorithm>
#include <cmath>
#include <limits>

namespace CppProject
{
	QSize ShaderPackProperties::BufferSize::Resolve(QSize outputSize) const
	{
		// OptiFine multiplies in float precision and truncates, including odd output resolutions.
		float pixelWidth = isRelative ? width * outputSize.width() : width;
		float pixelHeight = isRelative ? height * outputSize.height() : height;
		double maximumDimension = std::numeric_limits<int>::max();
		if (!std::isfinite(pixelWidth) || !std::isfinite(pixelHeight) || pixelWidth < 1.0f || pixelHeight < 1.0f ||
			pixelWidth > maximumDimension || pixelHeight > maximumDimension)
		{
			return QSize();
		}
		return QSize(static_cast<int>(pixelWidth), static_cast<int>(pixelHeight));
	}

	bool ShaderPackProperties::GetBufferSizes(QHash<int, BufferSize>& sizes, QString& error) const
	{
		sizes.clear();
		const QString prefix = "size.buffer.";
		QHash<QString, QString> properties = GetProperties(prefix);
		for (auto property = properties.constBegin(); property != properties.constEnd(); ++property)
		{
			QString name = property.key().mid(prefix.size());
			int attachmentIndex = ShaderPackRouting::FindAttachment(name);
			QStringList dimensions = property.value().split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
			bool isBufferName = name.startsWith("colortex") || name == "gcolor" || name == "gdepth" ||
				name == "gnormal" || name == "composite" || name.startsWith("gaux");
			if (!isBufferName || attachmentIndex < 0 || dimensions.size() != 2)
			{
				error = "Invalid shader-pack buffer size: " + property.key() + "=" + property.value();
				sizes.clear();
				return false;
			}
			bool hasIntegerWidth = false;
			bool hasIntegerHeight = false;
			dimensions[0].toInt(&hasIntegerWidth);
			dimensions[1].toInt(&hasIntegerHeight);
			BufferSize size;
			// Two integer tokens mean fixed pixels; decimal tokens such as 1.0 mean relative scaling.
			size.isRelative = !(hasIntegerWidth && hasIntegerHeight);
			bool hasValidWidth = false;
			bool hasValidHeight = false;
			size.width = dimensions[0].toFloat(&hasValidWidth);
			size.height = dimensions[1].toFloat(&hasValidHeight);
			if (!hasValidWidth || !hasValidHeight || !std::isfinite(size.width) || !std::isfinite(size.height) ||
				size.width <= 0.0f || size.height <= 0.0f)
			{
				error = "Invalid shader-pack buffer dimensions: " + property.key() + "=" + property.value();
				sizes.clear();
				return false;
			}
			sizes.insert(attachmentIndex, size);
		}
		return true;
	}

	bool ShaderPackProperties::Load(const ShaderPackSource& source, QString& error)
	{
		programConditions.clear();
		values.clear();
		if (!source.IsOpen())
		{
			error = "Shader-pack properties require an open archive.";
			return false;
		}
		if (!source.ContainsSource("shaders.properties"))
		{
			return true;
		}
		QByteArray properties;
		if (!source.ReadSource("shaders.properties", properties, error))
		{
			return false;
		}
		return Parse(properties, error);
	}

	bool ShaderPackProperties::Parse(const QByteArray& source, QString& error)
	{
		programConditions.clear();
		values.clear();
		QString text = QString::fromUtf8(source);
		if (text.startsWith(QChar(0xFEFF)))
		{
			text.remove(0, 1);
		}
		QString logicalLine;
		bool isContinued = false;
		for (QString line : text.split('\n'))
		{
			if (line.endsWith('\r'))
			{
				line.chop(1);
			}
			if (!isContinued)
			{
				QString trimmedLine = line.trimmed();
				if (trimmedLine.startsWith('#') || trimmedLine.startsWith('!'))
				{
					continue;
				}
			}
			if (isContinued)
			{
				int firstCharacter = 0;
				while (firstCharacter < line.size() && line[firstCharacter].isSpace())
				{
					firstCharacter++;
				}
				line = line.mid(firstCharacter);
			}
			int trailingBackslashes = 0;
			for (int characterIndex = line.size() - 1; characterIndex >= 0 && line[characterIndex] == '\\'; characterIndex--)
			{
				trailingBackslashes++;
			}
			// Only an unescaped final backslash joins the following physical line.
			isContinued = trailingBackslashes % 2 == 1;
			if (isContinued)
			{
				line.chop(1);
			}
			logicalLine += line;
			if (!isContinued)
			{
				if (!ParseLine(logicalLine, error))
				{
					programConditions.clear();
					values.clear();
					return false;
				}
				logicalLine.clear();
			}
		}
		if (!logicalLine.isEmpty() && !ParseLine(logicalLine, error))
		{
			programConditions.clear();
			values.clear();
			return false;
		}
		return true;
	}

	bool ShaderPackProperties::ParseLine(const QString& line, QString& error)
	{
		int firstCharacter = 0;
		while (firstCharacter < line.size() && line[firstCharacter].isSpace())
		{
			firstCharacter++;
		}
		if (firstCharacter == line.size() || line[firstCharacter] == '#' || line[firstCharacter] == '!')
		{
			return true;
		}
		int separatorIndex = line.size();
		bool isEscaped = false;
		for (int characterIndex = firstCharacter; characterIndex < line.size(); characterIndex++)
		{
			QChar character = line[characterIndex];
			if (isEscaped)
			{
				isEscaped = false;
				continue;
			}
			if (character == '\\')
			{
				isEscaped = true;
				continue;
			}
			if (character == '=' || character == ':' || character.isSpace())
			{
				separatorIndex = characterIndex;
				break;
			}
		}
		QString encodedKey = line.mid(firstCharacter, separatorIndex - firstCharacter);
		QString key;
		if (!DecodeEscapes(encodedKey, key, error))
		{
			return false;
		}
		static const QRegularExpression programKey("^program\\.([^.]+)\\.enabled$");
		QRegularExpressionMatch keyMatch = programKey.match(key);
		int valueIndex = separatorIndex;
		while (valueIndex < line.size() && line[valueIndex].isSpace())
		{
			valueIndex++;
		}
		if (valueIndex < line.size() && (line[valueIndex] == '=' || line[valueIndex] == ':'))
		{
			valueIndex++;
		}
		while (valueIndex < line.size() && line[valueIndex].isSpace())
		{
			valueIndex++;
		}
		QString expression;
		if (!DecodeEscapes(line.mid(valueIndex), expression, error))
		{
			return false;
		}
		values.insert(key, expression.trimmed());
		if (keyMatch.hasMatch())
		{
			programConditions.insert(keyMatch.captured(1), expression.trimmed());
		}
		return true;
	}

	bool ShaderPackProperties::DecodeEscapes(const QString& encoded, QString& decoded, QString& error)
	{
		decoded.clear();
		for (int characterIndex = 0; characterIndex < encoded.size(); characterIndex++)
		{
			QChar character = encoded[characterIndex];
			if (character != '\\' || characterIndex + 1 == encoded.size())
			{
				decoded.append(character);
				continue;
			}
			characterIndex++;
			QChar escaped = encoded[characterIndex];
			if (escaped == 'u')
			{
				QString hexDigits = encoded.mid(characterIndex + 1, 4);
				static const QRegularExpression unicodeDigits("^[0-9a-fA-F]{4}$");
				if (!unicodeDigits.match(hexDigits).hasMatch())
				{
					error = "Malformed Unicode escape in shader-pack properties.";
					return false;
				}
				decoded.append(QChar(hexDigits.toUShort(nullptr, 16)));
				characterIndex += 4;
			}
			else if (escaped == 't')
			{
				decoded.append('\t');
			}
			else if (escaped == 'n')
			{
				decoded.append('\n');
			}
			else if (escaped == 'r')
			{
				decoded.append('\r');
			}
			else if (escaped == 'f')
			{
				decoded.append('\f');
			}
			else
			{
				decoded.append(escaped);
			}
		}
		return true;
	}

	QHash<QString, QString> ShaderPackProperties::GetProperties(const QString& prefix) const
	{
		QHash<QString, QString> selected;
		for (auto property = values.constBegin(); property != values.constEnd(); ++property)
		{
			if (property.key().startsWith(prefix))
			{
				selected.insert(property.key(), property.value());
			}
		}
		return selected;
	}

	bool ShaderPackProperties::GetAlphaTest(const QString& program, QString& expression, QString& error) const
	{
		expression = "miPackFragmentAlpha > 0.1";
		QString value = values.value("alphaTest." + program);
		if (value.isEmpty())
		{
			return true;
		}
		if (value == "off")
		{
			expression.clear();
			return true;
		}
		QStringList tokens = value.split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
		const QHash<QString, QString> comparisons = {{"LESS", "<"}, {"LEQUAL", "<="}, {"EQUAL", "=="},
			{"GEQUAL", ">="}, {"GREATER", ">"}, {"NOTEQUAL", "!="}, {"ALWAYS", ""}, {"NEVER", ""}};
		bool hasValidReference = false;
		double reference = tokens.value(1).toDouble(&hasValidReference);
		if (tokens.size() != 2 || !comparisons.contains(tokens[0]) || !hasValidReference || !std::isfinite(reference))
		{
			error = "Invalid alphaTest." + program + ": " + value;
			return false;
		}
		if (tokens[0] == "ALWAYS" || tokens[0] == "NEVER")
		{
			expression = tokens[0] == "ALWAYS" ? "true" : "false";
			return true;
		}
		// Fixed-function glAlphaFunc clamps the reference to the normalized alpha range.
		QString referenceLiteral = QString::number(std::clamp(reference, 0.0, 1.0), 'g', 17);
		if (!referenceLiteral.contains('.') && !referenceLiteral.contains('e'))
		{
			referenceLiteral += ".0";
		}
		expression = "miPackFragmentAlpha " + comparisons.value(tokens[0]) + " " + referenceLiteral;
		return true;
	}

	bool ShaderPackProperties::GetAlphaTestReference(const QString& program, float& reference, QString& error) const
	{
		reference = 0.1f;
		QString value = values.value("alphaTest." + program);
		if (value.isEmpty())
		{
			return true;
		}
		if (value == "off")
		{
			reference = 0.0f;
			return true;
		}
		QStringList tokens = value.split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
		bool hasValidReference = false;
		double parsedReference = tokens.value(1).toDouble(&hasValidReference);
		const QSet<QString> comparisonNames = {"LESS", "LEQUAL", "EQUAL", "GEQUAL", "GREATER", "NOTEQUAL", "ALWAYS", "NEVER"};
		if (tokens.size() != 2 || !comparisonNames.contains(tokens[0]) || !hasValidReference || !std::isfinite(parsedReference))
		{
			error = "Invalid alphaTest." + program + ": " + value;
			return false;
		}
		// OptiFine only exposes the reference for its default GREATER alpha state.
		if (tokens[0] == "GREATER")
		{
			reference = static_cast<float>(std::clamp(parsedReference, 0.0, 1.0));
		}
		else
		{
			reference = 0.0f;
		}
		return true;
	}

	bool ShaderPackProperties::GetBufferFlips(const QString& program, QHash<int, bool>& flips, QString& error) const
	{
		flips.clear();
		QString prefix = "flip." + program + ".";
		QHash<QString, QString> properties = GetProperties(prefix);
		static const QRegularExpression attachment("^colortex([0-9]+)$");
		for (auto property = properties.constBegin(); property != properties.constEnd(); ++property)
		{
			QRegularExpressionMatch match = attachment.match(property.key().mid(prefix.size()));
			bool hasValidIndex = false;
			int index = match.captured(1).toInt(&hasValidIndex);
			QString value = property.value();
			if (!match.hasMatch() || !hasValidIndex || index >= 16 || (value != "true" && value != "false"))
			{
				error = "Invalid shader-pack buffer flip: " + property.key() + "=" + value;
				flips.clear();
				return false;
			}
			flips.insert(index, value == "true");
		}
		return true;
	}

	bool ShaderPackProperties::FindProgramCondition(const QString& name, const QString& world, QString& expression) const
	{
		QString programPath = world.isEmpty() ? name : world + "/" + name;
		auto condition = programConditions.constFind(programPath);
		if (condition == programConditions.constEnd())
		{
			expression.clear();
			return false;
		}
		expression = condition.value();
		return true;
	}
}
