#pragma once

#include <QByteArray>
#include <QHash>
#include <QString>
#include <QSize>

namespace CppProject
{
	struct ShaderPackSource;

	// Reads Java-style shader properties, program enablement, and buffer flip declarations.
	struct ShaderPackProperties
	{
		// Stores an OptiFine fixed pixel size or a scale relative to the preview/export dimensions.
		struct BufferSize
		{
			// Resolves the declaration against the supplied output size; returns an empty size on overflow/zero.
			QSize Resolve(QSize outputSize) const;
			bool isRelative = true;
			float width = 1.0f;
			float height = 1.0f;
		};

		// Loads optional shaders.properties from an open archive; reports malformed program properties.
		bool Load(const ShaderPackSource& source, QString& error);

		// Parses Java-style property separators, escapes, and line continuations from UTF-8 text.
		bool Parse(const QByteArray& source, QString& error);

		// Finds the condition for the selected program/dimension; does not cross dimensions.
		bool FindProgramCondition(const QString& name, const QString& world, QString& expression) const;

		// Returns decoded properties with the requested key prefix (including that prefix in each key).
		QHash<QString, QString> GetProperties(const QString& prefix) const;

		// Returns declared flip overrides for one program, rejecting invalid boolean values/slot indices.
		bool GetBufferFlips(const QString& program, QHash<int, bool>& flips, QString& error) const;
		// Reads fixed/relative size.buffer declarations by attachment, rejecting invalid names and dimensions.
		bool GetBufferSizes(QHash<int, BufferSize>& sizes, QString& error) const;

		// Returns the fixed-function alpha comparison for output zero, or an empty expression when disabled.
		bool GetAlphaTest(const QString& program, QString& expression, QString& error) const;
		// Returns the alphaTestRef uniform value OptiFine supplies for one program.
		bool GetAlphaTestReference(const QString& program, float& reference, QString& error) const;

	private:
		// Parses one logical property line and retains decoded values plus program conditions.
		bool ParseLine(const QString& line, QString& error);

		// Decodes Java property escapes; returns false on a malformed Unicode escape.
		static bool DecodeEscapes(const QString& encoded, QString& decoded, QString& error);

		QHash<QString, QString> programConditions;
		QHash<QString, QString> values;
	};
}
