#pragma once

#include <QByteArray>
#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

struct zip;

namespace CppProject
{
	// One shader program discovered inside an OptiFine-style shader pack.
	struct ShaderPackProgram
	{
		// Returns whether the program has a vertex and fragment stage.
		bool HasGraphicsStages() const;

		// Returns whether the program has a compute stage.
		bool HasComputeStage() const;

		QString world;
		QString name;
		QString vertexPath;
		QString tessellationControlPath;
		QString tessellationEvaluationPath;
		QString geometryPath;
		QString fragmentPath;
		QString computePath;
	};

	// Reads shader sources and program stages directly from a shader-pack ZIP.
	struct ShaderPackSource
	{
		ShaderPackSource();
		~ShaderPackSource();

		ShaderPackSource(const ShaderPackSource&) = delete;
		ShaderPackSource& operator=(const ShaderPackSource&) = delete;

		// Opens a shader-pack ZIP and indexes its shader directory and program stages.
		bool Open(const QString& archivePath, QString& error);

		// Closes the current archive and clears its indexed files and programs.
		void Close();

		// Returns whether a shader-pack archive is open.
		bool IsOpen() const;

		// Returns the path of the opened archive.
		QString GetArchivePath() const;

		// Returns the shader directory relative to the ZIP root.
		QString GetShaderDirectory() const;

		// Returns the world folders for which shader programs were found.
		QStringList GetWorlds() const;

		// Returns the program stages discovered in the shader pack.
		const QVector<ShaderPackProgram>& GetPrograms() const;

		// Finds a named program for a dimension, falling back only to the pack root.
		// Returns nullptr when neither the dimension nor root declares that program.
		const ShaderPackProgram* FindProgram(const QString& name, const QString& world) const;

		// Reads a shader file relative to the shader directory.
		bool ReadSource(const QString& relativePath, QByteArray& source, QString& error) const;

		// Returns whether a normalized file path exists inside the selected shader directory.
		bool ContainsSource(const QString& relativePath) const;

		// Reads every discovered stage and reachable include once for global option discovery.
		bool ReadOptionSources(QHash<QString, QByteArray>& sources, QString& error) const;

		// Reads a shader file and expands its nested OptiFine-style includes.
		bool ExpandIncludes(const QString& relativePath, QByteArray& source, QString& error) const;

	private:
		// Resolves an include path while keeping it inside the shader directory.
		bool ResolveIncludePath(const QString& currentPath, const QString& includePath, QString& resolvedPath, QString& error) const;

		// Recursively expands includes and detects cycles and excessive nesting.
		bool ExpandIncludesInternal(const QString& relativePath, QSet<QString>& includeStack, qint64 depth, QByteArray& source, QString& error) const;

		// Discovers shader directory roots and groups stage files into programs.
		bool IndexShaderPack(QString& error);

		// Normalizes a ZIP entry path to forward slashes and rejects absolute paths.
		static bool NormalizeArchivePath(QString path, QString& normalizedPath);

		struct zip* archive = nullptr;
		QString archivePath;
		QString shaderDirectory;
		QHash<QString, quint64> archiveEntries;
		QVector<ShaderPackProgram> programs;
		QStringList worlds;
	};
}
