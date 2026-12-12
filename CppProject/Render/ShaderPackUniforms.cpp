#include "ShaderPackUniforms.hpp"

#include "ShaderPackProperties.hpp"

#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <limits>

namespace CppProject
{
	struct ShaderPackExpressionNode
	{
		enum Kind { Number, Reference, Call, Unary, Binary };
		Kind kind = Number;
		QString token;
		double number = 0.0;
		int sourcePosition = 0;
		QVector<std::shared_ptr<ShaderPackExpressionNode>> arguments;
	};
}

namespace
{
	using Node = CppProject::ShaderPackExpressionNode;
	using NodePointer = std::shared_ptr<Node>;
	using Value = CppProject::ShaderPackUniforms::Value;

	// Parses arithmetic/boolean expressions into bounded ASTs; property text never enters a scripting engine.
	struct ExpressionParser
	{
		QStringList tokens;
		int position = 0;
		QString error;

		// Tokenizes and parses an entire expression, returning null on any trailing or invalid syntax.
		NodePointer Parse(const QString& source)
		{
			// Dotted identifiers include OptiFine matrix components such as gbufferProjection.2.3.
			static const QRegularExpression tokenPattern(
				"\\s*([A-Za-z_]\\w*(?:\\.[A-Za-z0-9_]+)*|(?:[0-9]+(?:\\.[0-9]*)?|\\.[0-9]+)(?:[eE][+-]?[0-9]+)?|&&|\\|\\||==|!=|<=|>=|[()+*/%,!<>-])");
			int characterIndex = 0;
			while (characterIndex < source.size())
			{
				if (source.mid(characterIndex).trimmed().isEmpty())
				{
					break;
				}
				QRegularExpressionMatch match = tokenPattern.match(source, characterIndex,
					QRegularExpression::NormalMatch, QRegularExpression::AnchoredMatchOption);
				if (!match.hasMatch() || tokens.size() >= 8192)
				{
					error = "Invalid or excessive expression tokens near: " + source.mid(characterIndex, 40);
					return {};
				}
				tokens.append(match.captured(1));
				characterIndex = match.capturedEnd();
			}
			NodePointer expression = ParseBinary(1, 0);
			if (position != tokens.size() || !error.isEmpty())
			{
				if (error.isEmpty())
				{
					error = "Unexpected expression token: " + tokens.value(position);
				}
				return {};
			}
			return expression;
		}

		// Returns precedence for a binary operator, or zero for a nonoperator token.
		int Precedence(const QString& token) const
		{
			static const QMap<QString, int> precedence = {{"||", 1}, {"&&", 2}, {"==", 3}, {"!=", 3},
				{"<", 4}, {">", 4}, {"<=", 4}, {">=", 4}, {"+", 5}, {"-", 5}, {"*", 6}, {"/", 6}, {"%", 6}};
			return precedence.value(token, 0);
		}

		// Parses a precedence-climbing binary expression; nesting is bounded to protect recursive evaluation.
		NodePointer ParseBinary(int minimumPrecedence, int depth)
		{
			NodePointer left = ParsePrimary(depth + 1);
			while (left && error.isEmpty())
			{
				QString operation = tokens.value(position);
				int precedence = Precedence(operation);
				if (precedence < minimumPrecedence)
				{
					break;
				}
				position++;
				NodePointer right = ParseBinary(precedence + 1, depth + 1);
				if (!right)
				{
					return {};
				}
				NodePointer binary = std::make_shared<Node>();
				binary->kind = Node::Binary;
				binary->token = operation;
				binary->arguments = {left, right};
				left = binary;
			}
			return left;
		}

		// Parses a literal, reference, function, unary operator, or parenthesized expression.
		NodePointer ParsePrimary(int depth)
		{
			if (depth > 128 || position >= tokens.size())
			{
				error = "Missing expression operand or excessive nesting.";
				return {};
			}
			NodePointer node = std::make_shared<Node>();
			node->sourcePosition = position;
			node->token = tokens[position++];
			if (node->token == "!" || node->token == "-" || node->token == "+")
			{
				node->kind = Node::Unary;
				node->arguments.append(ParsePrimary(depth + 1));
				return error.isEmpty() ? node : NodePointer();
			}
			if (node->token == "(")
			{
				NodePointer inner = ParseBinary(1, depth + 1);
				if (tokens.value(position) != ")")
				{
					error = "Missing closing expression parenthesis.";
					return {};
				}
				position++;
				return inner;
			}
			bool isNumber = false;
			node->number = node->token.toDouble(&isNumber);
			if (isNumber)
			{
				return node;
			}
			if (node->token == "true" || node->token == "false")
			{
				node->number = node->token == "true" ? 1.0 : 0.0;
				return node;
			}
			if (node->token.isEmpty() || (!node->token[0].isLetter() && node->token[0] != '_'))
			{
				error = "Invalid expression operand: " + node->token;
				return {};
			}
			node->kind = Node::Reference;
			if (tokens.value(position) != "(")
			{
				return node;
			}
			position++;
			node->kind = Node::Call;
			if (tokens.value(position) != ")")
			{
				while (error.isEmpty())
				{
					node->arguments.append(ParseBinary(1, depth + 1));
					if (tokens.value(position) != ",")
					{
						break;
					}
					position++;
				}
			}
			if (tokens.value(position) != ")")
			{
				error = "Missing closing function parenthesis: " + node->token;
				return {};
			}
			position++;
			return error.isEmpty() ? node : NodePointer();
		}
	};

	// Constructs one scalar expression result; all scalar arithmetic follows OptiFine float-expression semantics.
	Value Scalar(double number)
	{
		return {"float", {number}};
	}
}

namespace CppProject
{
	struct ShaderPackUniforms::Evaluation
	{
		const QMap<QString, Definition>& definitions;
		const Values& inputs;
		SmoothHistory& history;
		double frameSeconds;
		Values cache;
		QSet<QString> visiting;
		QSet<QString> updatedSmooth;
		QString error;
		QString definitionName;

		// Resolves named definitions once per frame, supporting vector swizzles and detecting cycles.
		Value Resolve(const QString& name)
		{
			if (cache.contains(name))
			{
				return cache.value(name);
			}
			if (visiting.contains(name))
			{
				error = "Cyclic custom uniform dependency: " + name;
				return {};
			}
			if (definitions.contains(name))
			{
				visiting.insert(name);
				QString previousDefinition = definitionName;
				definitionName = name;
				Definition definition = definitions.value(name);
				Value result = EvaluateNode(definition.expression, 0);
				definitionName = previousDefinition;
				visiting.remove(name);
				int expectedSize = definition.type.startsWith("vec") ? definition.type.right(1).toInt() : 1;
				if (error.isEmpty() && result.components.size() != expectedSize)
				{
					error = "Custom uniform component count does not match " + definition.type + ": " + name;
				}
				if (!error.isEmpty())
				{
					return {};
				}
				result.type = definition.type;
				for (double& component : result.components)
				{
					if (!std::isfinite(component) || std::abs(component) > std::numeric_limits<float>::max())
					{
						error = "Nonfinite custom uniform: " + name;
						return {};
					}
					if (definition.type == "int")
					{
						if (component < std::numeric_limits<int>::min() || component > std::numeric_limits<int>::max())
						{
							error = "Custom integer uniform is outside its storage range: " + name;
							return {};
						}
						component = std::trunc(component);
					}
					else if (definition.type == "bool")
					{
						component = component != 0.0 ? 1.0 : 0.0;
					}
				}
				cache.insert(name, result);
				return result;
			}
			if (inputs.contains(name))
			{
				return inputs.value(name);
			}
			int separator = name.lastIndexOf('.');
			if (separator >= 0)
			{
				QString base = name.left(separator);
				QString field = name.mid(separator + 1);
				if (field.size() == 1 && (definitions.contains(base) || inputs.contains(base)))
				{
					int componentIndex = QString("xyzw").indexOf(field);
					if (componentIndex < 0)
					{
						componentIndex = QString("rgba").indexOf(field);
					}
					Value vector = Resolve(base);
					if (componentIndex >= 0 && componentIndex < vector.components.size())
					{
						return Scalar(vector.components[componentIndex]);
					}
				}
			}
			error = "Unavailable custom uniform input: " + name;
			return {};
		}

		// Reads a scalar operand and reports vector/type misuse rather than coercing it silently.
		double Number(const Value& value)
		{
			if (value.components.size() != 1)
			{
				if (error.isEmpty())
				{
					error = "A scalar expression received a vector or unavailable value.";
				}
				return 0.0;
			}
			return value.components[0];
		}

		// Evaluates AST operands with short-circuit booleans and lazy if branches.
		Value EvaluateNode(const NodePointer& node, int depth)
		{
			if (!node || depth > 256 || visiting.size() > 128 || !error.isEmpty())
			{
				if (error.isEmpty())
				{
					error = "Custom uniform evaluation exceeds the supported nesting depth.";
				}
				return {};
			}
			if (node->kind == Node::Number)
			{
				return Scalar(node->number);
			}
			if (node->kind == Node::Reference)
			{
				return Resolve(node->token);
			}
			if (node->kind == Node::Unary)
			{
				Value operand = EvaluateNode(node->arguments[0], depth + 1);
				double number = Number(operand);
				if (node->token == "!")
				{
					return Scalar(number == 0.0 ? 1.0 : 0.0);
				}
				return Scalar(node->token == "-" ? -number : number);
			}
			if (node->kind == Node::Binary)
			{
				Value leftValue = EvaluateNode(node->arguments[0], depth + 1);
				double left = Number(leftValue);
				QString operation = node->token;
				if (operation == "&&" && left == 0.0)
				{
					return Scalar(0.0);
				}
				if (operation == "||" && left != 0.0)
				{
					return Scalar(1.0);
				}
				Value rightValue = EvaluateNode(node->arguments[1], depth + 1);
				double right = Number(rightValue);
				if (operation == "+")
				{
					return Scalar(left + right);
				}
				if (operation == "-")
				{
					return Scalar(left - right);
				}
				if (operation == "*")
				{
					return Scalar(left * right);
				}
				if (operation == "/")
				{
					return Scalar(left / right);
				}
				if (operation == "%")
				{
					return Scalar(std::fmod(left, right));
				}
				if (operation == "<")
				{
					return Scalar(left < right ? 1.0 : 0.0);
				}
				if (operation == ">")
				{
					return Scalar(left > right ? 1.0 : 0.0);
				}
				if (operation == "<=")
				{
					return Scalar(left <= right ? 1.0 : 0.0);
				}
				if (operation == ">=")
				{
					return Scalar(left >= right ? 1.0 : 0.0);
				}
				if (operation == "==")
				{
					return Scalar(left == right ? 1.0 : 0.0);
				}
				if (operation == "!=")
				{
					return Scalar(left != right ? 1.0 : 0.0);
				}
				return Scalar(right != 0.0 ? 1.0 : 0.0);
			}
			return EvaluateCall(node, depth + 1);
		}

		// Evaluates supported OptiFine functions, retaining smoother values in target-owned trial history.
		Value EvaluateCall(const NodePointer& node, int depth)
		{
			QString name = node->token;
			int count = node->arguments.size();
			if (name == "if" && count >= 3 && count % 2 == 1)
			{
				for (int argumentIndex = 0; argumentIndex < count - 1; argumentIndex += 2)
				{
					Value condition = EvaluateNode(node->arguments[argumentIndex], depth + 1);
					if (Number(condition) != 0.0)
					{
						return EvaluateNode(node->arguments[argumentIndex + 1], depth + 1);
					}
				}
				return EvaluateNode(node->arguments.last(), depth + 1);
			}
			QVector<double> arguments;
			for (const NodePointer& argument : node->arguments)
			{
				Value value = EvaluateNode(argument, depth + 1);
				arguments.append(Number(value));
			}
			if (!error.isEmpty())
			{
				return {};
			}
			if (name == "vec2" || name == "vec3" || name == "vec4")
			{
				if (count == name.right(1).toInt())
				{
					return {name, arguments};
				}
			}
			if (name == "smooth" && count >= 1 && count <= 4)
			{
				// OptiFine treats a literal first argument as an explicit smoother ID.
				bool hasExplicitId = node->arguments[0]->kind == Node::Number;
				int valueIndex = hasExplicitId ? 1 : 0;
				if (count <= valueIndex)
				{
					error = "Explicit smooth ID has no value argument.";
					return {};
				}
				double value = arguments[valueIndex];
				double fadeUp = arguments.value(valueIndex + 1, 1.0);
				double fadeDown = arguments.value(valueIndex + 2, fadeUp);
				QString key = "auto:" + definitionName + ":" + QString::number(node->sourcePosition);
				if (hasExplicitId)
				{
					key = "id:" + QString::number(std::trunc(arguments[0]), 'f', 0);
				}
				double previous = history.value(key, value);
				if (updatedSmooth.contains(key))
				{
					return Scalar(previous);
				}
				double fade = value >= previous ? fadeUp : fadeDown;
				double result = value;
				if (frameSeconds <= 0.0)
				{
					result = previous;
				}
				else if (fade > frameSeconds && std::abs(value - previous) > 0.000001)
				{
					// The reference SmoothFloat curve uses these coefficients to approximate its fade duration.
					double ratio = fade / frameSeconds;
					double speed = 4.61 - 1.0 / (0.13 + ratio / 10.0);
					double factor = std::clamp(frameSeconds / fade * speed, 0.0, 1.0);
					result = previous + (value - previous) * factor;
				}
				history.insert(key, result);
				updatedSmooth.insert(key);
				return Scalar(result);
			}
			if ((name == "min" || name == "max") && count >= 2)
			{
				double result = arguments[0];
				for (int argumentIndex = 1; argumentIndex < count; argumentIndex++)
				{
					result = name == "min" ? std::min(result, arguments[argumentIndex]) : std::max(result, arguments[argumentIndex]);
				}
				return Scalar(result);
			}
			if (name == "in" && count >= 2)
			{
				for (int argumentIndex = 1; argumentIndex < count; argumentIndex++)
				{
					if (arguments[0] == arguments[argumentIndex])
					{
						return Scalar(1.0);
					}
				}
				return Scalar(0.0);
			}
			if (count == 3)
			{
				if (name == "clamp")
				{
					return Scalar(std::max(arguments[1], std::min(arguments[0], arguments[2])));
				}
				if (name == "equals")
				{
					return Scalar(std::abs(arguments[0] - arguments[1]) <= arguments[2] ? 1.0 : 0.0);
				}
				if (name == "lerp")
				{
					return Scalar(arguments[1] + arguments[0] * (arguments[2] - arguments[1]));
				}
			}
			if (count == 2)
			{
				if (name == "pow")
				{
					return Scalar(std::pow(arguments[0], arguments[1]));
				}
				if (name == "atan2")
				{
					return Scalar(std::atan2(arguments[0], arguments[1]));
				}
				if (name == "fmod")
				{
					return Scalar(arguments[0] - arguments[1] * std::floor(arguments[0] / arguments[1]));
				}
			}
			if (count == 1)
			{
				double value = arguments[0];
				if (name == "abs")
				{
					return Scalar(std::abs(value));
				}
				if (name == "floor")
				{
					return Scalar(std::floor(value));
				}
				if (name == "ceil")
				{
					return Scalar(std::ceil(value));
				}
				if (name == "round")
				{
					return Scalar(std::floor(value + 0.5));
				}
				if (name == "frac")
				{
					return Scalar(value - std::floor(value));
				}
				if (name == "exp")
				{
					return Scalar(std::exp(value));
				}
				if (name == "log")
				{
					return Scalar(std::log(value));
				}
				if (name == "sqrt")
				{
					return Scalar(std::sqrt(value));
				}
				if (name == "sin")
				{
					return Scalar(std::sin(value));
				}
				if (name == "cos")
				{
					return Scalar(std::cos(value));
				}
				if (name == "tan")
				{
					return Scalar(std::tan(value));
				}
				if (name == "asin")
				{
					return Scalar(std::asin(value));
				}
				if (name == "acos")
				{
					return Scalar(std::acos(value));
				}
				if (name == "atan")
				{
					return Scalar(std::atan(value));
				}
				if (name == "signum")
				{
					return Scalar(value > 0.0 ? 1.0 : (value < 0.0 ? -1.0 : 0.0));
				}
			}
			error = "Unsupported custom expression function or argument count: " + name;
			return {};
		}
	};

	bool ShaderPackUniforms::Load(const ShaderPackProperties& properties, QString& error)
	{
		definitions.clear();
		QHash<QString, QString> declarations = properties.GetProperties("");
		QStringList keys = declarations.keys();
		keys.sort();
		static const QRegularExpression keyPattern("^(uniform|variable)\\.(float|int|bool|vec2|vec3|vec4)\\.([A-Za-z_]\\w*)$");
		for (const QString& key : keys)
		{
			if (!key.startsWith("uniform.") && !key.startsWith("variable."))
			{
				continue;
			}
			QRegularExpressionMatch match = keyPattern.match(key);
			if (!match.hasMatch())
			{
				error = "Unsupported custom uniform declaration: " + key;
				definitions.clear();
				return false;
			}
			ExpressionParser parser;
			Definition definition;
			definition.type = match.captured(2);
			definition.isUniform = match.captured(1) == "uniform";
			if (definitions.contains(match.captured(3)))
			{
				error = "Duplicate custom uniform/variable name: " + match.captured(3);
				definitions.clear();
				return false;
			}
			definition.expression = parser.Parse(declarations.value(key));
			if (!definition.expression)
			{
				error = key + ": " + parser.error;
				definitions.clear();
				return false;
			}
			definitions.insert(match.captured(3), definition);
		}
		return true;
	}

	ShaderPackUniforms::Values ShaderPackUniforms::Evaluate(const Values& inputs, SmoothHistory& history,
		double frameSeconds, QStringList& unavailable) const
	{
		unavailable.clear();
		Evaluation evaluation = {definitions, inputs, history, frameSeconds};
		Values outputs;
		for (auto definition = definitions.constBegin(); definition != definitions.constEnd(); ++definition)
		{
			if (!definition.value().isUniform)
			{
				continue;
			}
			evaluation.error.clear();
			SmoothHistory previousHistory = history;
			Values previousCache = evaluation.cache;
			QSet<QString> previousSmoothKeys = evaluation.updatedSmooth;
			Value result = evaluation.Resolve(definition.key());
			if (evaluation.error.isEmpty())
			{
				outputs.insert(definition.key(), result);
			}
			else
			{
				// A failed output must not advance a smoother or cache half-evaluated dependencies.
				history = previousHistory;
				evaluation.cache = previousCache;
				evaluation.updatedSmooth = previousSmoothKeys;
				unavailable.append(definition.key() + ": " + evaluation.error);
			}
		}
		return outputs;
	}
}
