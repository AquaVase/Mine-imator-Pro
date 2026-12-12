#pragma once

#include <QHash>
#include <QMap>
#include <QStringList>
#include <QVector>

#include <memory>

namespace CppProject
{
	struct ShaderPackProperties;
	struct ShaderPackExpressionNode;

	// Evaluates archive custom-uniform expressions from explicit scene inputs without executing scripts.
	struct ShaderPackUniforms
	{
		struct Value
		{
			QString type;
			QVector<double> components;
		};
		using Values = QHash<QString, Value>;
		using SmoothHistory = QHash<QString, double>;

		// Parses uniform/variable definitions and rejects malformed expressions or unsupported declared types.
		bool Load(const ShaderPackProperties& properties, QString& error);
		// Evaluates each uniform once; records unresolved/nonfinite outputs and updates the supplied trial history.
		Values Evaluate(const Values& inputs, SmoothHistory& history, double frameSeconds, QStringList& unavailable) const;

	private:
		struct Definition
		{
			QString type;
			std::shared_ptr<ShaderPackExpressionNode> expression;
			bool isUniform = false;
		};
		struct Evaluation;
		QMap<QString, Definition> definitions;
	};
}
