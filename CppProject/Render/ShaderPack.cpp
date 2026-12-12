#include "ShaderPack.hpp"

#define ZIP_STATIC
#include <zip.h>

#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>

namespace CppProject
{
	namespace
	{
		const qint64 MaxShaderSourceSize = 8 * 1024 * 1024;
		const qint64 MaxExpandedShaderSize = 32 * 1024 * 1024;
		const qint64 MaxShaderIncludeDepth = 64;

		QString GetStageName(const QString& path)
		{
			return QFileInfo(path).suffix().toLower();
		}

		QString GetProgramName(const QString& path)
		{
			return QFileInfo(path).completeBaseName();
		}
	}

	bool ShaderPackProgram::HasGraphicsStages() const
	{
		return !vertexPath.isEmpty() && !fragmentPath.isEmpty();
	}

	bool ShaderPackProgram::HasComputeStage() const
	{
		return !computePath.isEmpty();
	}

	ShaderPackSource::ShaderPackSource()
	{
	}

	ShaderPackSource::~ShaderPackSource()
	{
		Close();
	}

	bool ShaderPackSource::Open(const QString& archivePath, QString& error)
	{
		Close();
		error.clear();

		QByteArray archivePathUtf8 = archivePath.toUtf8();
		int zipErrorCode = 0;
		archive = zip_open(archivePathUtf8.constData(), ZIP_RDONLY, &zipErrorCode);
		if (!archive)
		{
			zip_error_t zipError;
			zip_error_init_with_code(&zipError, zipErrorCode);
			error = "Could not open shader-pack archive: " + QString::fromLocal8Bit(zip_error_strerror(&zipError));
			zip_error_fini(&zipError);
			return false;
		}

		this->archivePath = archivePath;
		if (!IndexShaderPack(error))
		{
			Close();
			return false;
		}

		return true;
	}

	void ShaderPackSource::Close()
	{
		if (archive)
		{
			zip_discard(archive);
			archive = nullptr;
		}

		archivePath.clear();
		shaderDirectory.clear();
		archiveEntries.clear();
		programs.clear();
		worlds.clear();
	}

	bool ShaderPackSource::IsOpen() const
	{
		return archive != nullptr;
	}

	QString ShaderPackSource::GetArchivePath() const
	{
		return archivePath;
	}

	QString ShaderPackSource::GetShaderDirectory() const
	{
		return shaderDirectory;
	}

	QStringList ShaderPackSource::GetWorlds() const
	{
		return worlds;
	}

	const QVector<ShaderPackProgram>& ShaderPackSource::GetPrograms() const
	{
		return programs;
	}

	const ShaderPackProgram* ShaderPackSource::FindProgram(const QString& name, const QString& world) const
	{
		const ShaderPackProgram* rootProgram = nullptr;
		for (const ShaderPackProgram& program : programs)
		{
			if (program.name != name)
			{
				continue;
			}
			if (program.world == world)
			{
				return &program;
			}
			if (program.world.isEmpty())
			{
				rootProgram = &program;
			}
		}
		return rootProgram;
	}

	bool ShaderPackSource::ReadSource(const QString& relativePath, QByteArray& source, QString& error) const
	{
		source.clear();
		error.clear();
		if (!archive)
		{
			error = "No shader-pack archive is open.";
			return false;
		}

		QString normalizedPath;
		if (!NormalizeArchivePath(relativePath, normalizedPath))
		{
			error = "Invalid shader source path: " + relativePath;
			return false;
		}

		QString archiveEntryPath = shaderDirectory + "/" + normalizedPath;
		if (!archiveEntries.contains(archiveEntryPath))
		{
			error = "Shader source was not found in the pack: " + relativePath;
			return false;
		}

		quint64 entryIndex = archiveEntries.value(archiveEntryPath);
		zip_stat_t entryInfo;
		zip_stat_init(&entryInfo);
		if (zip_stat_index(archive, entryIndex, 0, &entryInfo) != 0)
		{
			error = "Could not read shader source metadata: " + relativePath;
			return false;
		}
		if (entryInfo.size > static_cast<zip_uint64_t>(MaxShaderSourceSize))
		{
			error = "Shader source exceeds the maximum supported size: " + relativePath;
			return false;
		}

		zip_file_t* zipFile = zip_fopen_index(archive, entryIndex, 0);
		if (!zipFile)
		{
			error = "Could not open shader source: " + relativePath;
			return false;
		}

		char buffer[16384];
		while (true)
		{
			zip_int64_t bytesRead = zip_fread(zipFile, buffer, sizeof(buffer));
			if (bytesRead < 0)
			{
				zip_fclose(zipFile);
				source.clear();
				error = "Could not decompress shader source: " + relativePath;
				return false;
			}
			if (bytesRead == 0)
			{
				break;
			}
			if (source.size() + bytesRead > MaxShaderSourceSize)
			{
				zip_fclose(zipFile);
				source.clear();
				error = "Shader source exceeds the maximum supported size: " + relativePath;
				return false;
			}

			source.append(buffer, static_cast<int>(bytesRead));
		}

		zip_fclose(zipFile);
		return true;
	}

	bool ShaderPackSource::ContainsSource(const QString& relativePath) const
	{
		QString normalizedPath;
		if (!archive || !NormalizeArchivePath(relativePath, normalizedPath))
		{
			return false;
		}
		QString entryPath = shaderDirectory + "/" + normalizedPath;
		return archiveEntries.contains(entryPath);
	}

	bool ShaderPackSource::ReadOptionSources(QHash<QString, QByteArray>& sources, QString& error) const
	{
		sources.clear();
		if (!IsOpen())
		{
			error = "Shader option discovery requires an open archive.";
			return false;
		}
		QStringList pendingPaths;
		for (const ShaderPackProgram& program : programs)
		{
			pendingPaths.append({program.vertexPath, program.fragmentPath, program.geometryPath,
				program.computePath, program.tessellationControlPath, program.tessellationEvaluationPath});
		}
		static const QRegularExpression includePattern("^\\s*#include\\s+[\"<]([^\">]+)[\">]\\s*(?://.*)?$");
		for (int pathIndex = 0; pathIndex < pendingPaths.size(); pathIndex++)
		{
			QString path = pendingPaths[pathIndex];
			if (path.isEmpty() || sources.contains(path))
			{
				continue;
			}
			QByteArray fileSource;
			if (!ReadSource(path, fileSource, error))
			{
				sources.clear();
				return false;
			}
			sources.insert(path, fileSource);
			for (const QString& line : QString::fromUtf8(fileSource).split('\n'))
			{
				QRegularExpressionMatch match = includePattern.match(line);
				if (!match.hasMatch())
				{
					continue;
				}
				QString includePath;
				if (!ResolveIncludePath(path, match.captured(1), includePath, error))
				{
					sources.clear();
					return false;
				}
				pendingPaths.append(includePath);
			}
		}
		return true;
	}

	bool ShaderPackSource::ExpandIncludes(const QString& relativePath, QByteArray& source, QString& error) const
	{
		QSet<QString> includeStack;
		return ExpandIncludesInternal(relativePath, includeStack, 0, source, error);
	}

	bool ShaderPackSource::ResolveIncludePath(const QString& currentPath, const QString& includePath, QString& resolvedPath, QString& error) const
	{
		QString normalizedIncludePath = includePath;
		normalizedIncludePath.replace('\\', '/');
		QString combinedPath;
		if (normalizedIncludePath.startsWith('/'))
		{
			combinedPath = normalizedIncludePath.mid(1);
		}
		else
		{
			QString parentPath = QFileInfo(currentPath).path();
			combinedPath = parentPath + "/" + normalizedIncludePath;
		}

		QString cleanPath = QDir::cleanPath(combinedPath);
		if (!NormalizeArchivePath(cleanPath, resolvedPath))
		{
			error = "Shader include escapes the shader directory: " + includePath;
			return false;
		}
		return true;
	}

	bool ShaderPackSource::ExpandIncludesInternal(const QString& relativePath, QSet<QString>& includeStack, qint64 depth, QByteArray& source, QString& error) const
	{
		source.clear();
		QString normalizedPath;
		if (!NormalizeArchivePath(relativePath, normalizedPath))
		{
			error = "Invalid shader source path: " + relativePath;
			return false;
		}
		if (depth > MaxShaderIncludeDepth)
		{
			error = "Shader includes exceed the supported nesting depth at " + normalizedPath;
			return false;
		}
		if (includeStack.contains(normalizedPath))
		{
			error = "Shader include cycle detected at " + normalizedPath;
			return false;
		}

		QByteArray fileSource;
		if (!ReadSource(normalizedPath, fileSource, error))
		{
			return false;
		}

		includeStack.insert(normalizedPath);
		QString shaderText = QString::fromUtf8(fileSource);
		QStringList lines = shaderText.split('\n');
		QRegularExpression includePattern("^\\s*#include\\s+[\"<]([^\">]+)[\">]\\s*(?://.*)?$");
		QByteArray expandedSource;
		for (const QString& originalLine : lines)
		{
			QString line = originalLine;
			if (line.endsWith('\r'))
			{
				line.chop(1);
			}

			QRegularExpressionMatch match = includePattern.match(line);
			if (!match.hasMatch())
			{
				expandedSource.append(line.toUtf8());
				expandedSource.append('\n');
				if (expandedSource.size() > MaxExpandedShaderSize)
				{
					includeStack.remove(normalizedPath);
					error = "Expanded shader source exceeds the maximum supported size: " + normalizedPath;
					return false;
				}
				continue;
			}

			QString includePath;
			if (!ResolveIncludePath(normalizedPath, match.captured(1), includePath, error))
			{
				includeStack.remove(normalizedPath);
				return false;
			}

			QByteArray includeSource;
			if (!ExpandIncludesInternal(includePath, includeStack, depth + 1, includeSource, error))
			{
				includeStack.remove(normalizedPath);
				return false;
			}
			expandedSource.append(includeSource);
			if (!expandedSource.endsWith('\n'))
			{
				expandedSource.append('\n');
			}
			if (expandedSource.size() > MaxExpandedShaderSize)
			{
				includeStack.remove(normalizedPath);
				error = "Expanded shader source exceeds the maximum supported size: " + normalizedPath;
				return false;
			}
		}

		includeStack.remove(normalizedPath);
		source = expandedSource;
		return true;
	}

	bool ShaderPackSource::IndexShaderPack(QString& error)
	{
		archiveEntries.clear();
		programs.clear();
		worlds.clear();
		shaderDirectory.clear();

		zip_int64_t entryCount = zip_get_num_entries(archive, 0);
		if (entryCount < 0)
		{
			error = "Could not enumerate shader-pack archive entries.";
			return false;
		}

		QStringList shaderDirectoryCandidates;
		for (zip_uint64_t entryIndex = 0; entryIndex < static_cast<zip_uint64_t>(entryCount); entryIndex++)
		{
			const char* entryName = zip_get_name(archive, entryIndex, ZIP_FL_ENC_GUESS);
			if (!entryName)
			{
				continue;
			}

			QString entryPath;
			if (!NormalizeArchivePath(QString::fromUtf8(entryName), entryPath))
			{
				continue;
			}
			if (entryPath.endsWith('/'))
			{
				continue;
			}

			archiveEntries.insert(entryPath, entryIndex);
			if (entryPath == "shaders/shaders.properties")
			{
				shaderDirectoryCandidates.append("shaders");
			}
			else if (entryPath.endsWith("/shaders/shaders.properties"))
			{
				shaderDirectoryCandidates.append(entryPath.left(entryPath.size() - QString("/shaders/shaders.properties").size()) + "/shaders");
			}
		}

		if (shaderDirectoryCandidates.isEmpty())
		{
			error = "The archive does not contain shaders/shaders.properties.";
			return false;
		}

		std::sort(shaderDirectoryCandidates.begin(), shaderDirectoryCandidates.end(), [](const QString& left, const QString& right)
		{
			return left.size() < right.size();
		});
		shaderDirectory = shaderDirectoryCandidates.first();

		QHash<QString, qint64> programIndices;
		QSet<QString> worldSet;
		for (auto entryIt = archiveEntries.constBegin(); entryIt != archiveEntries.constEnd(); ++entryIt)
		{
			QString archiveEntryPath = entryIt.key();
			if (!archiveEntryPath.startsWith(shaderDirectory + "/"))
			{
				continue;
			}

			QString relativePath = archiveEntryPath.mid(shaderDirectory.size() + 1);
			QString stageName = GetStageName(relativePath);
			if (stageName != "vsh" && stageName != "tcs" && stageName != "tesh" &&
				stageName != "gsh" && stageName != "fsh" && stageName != "csh")
			{
				continue;
			}

			QString world;
			QString programPath = relativePath;
			QStringList pathParts = relativePath.split('/');
			if (pathParts.size() > 1 && pathParts.first().startsWith("world"))
			{
				world = pathParts.first();
				pathParts.removeFirst();
				programPath = pathParts.join('/');
				worldSet.insert(world);
			}

			QString programName = GetProgramName(programPath);
			QString programKey = world + "/" + programName;
			qint64 programIndex = programIndices.value(programKey, -1);
			if (programIndex < 0)
			{
				ShaderPackProgram program;
				program.world = world;
				program.name = programName;
				programIndex = programs.size();
				programIndices.insert(programKey, programIndex);
				programs.append(program);
			}

			ShaderPackProgram& program = programs[programIndex];
			if (stageName == "vsh")
			{
				program.vertexPath = relativePath;
			}
			else if (stageName == "tcs")
			{
				program.tessellationControlPath = relativePath;
			}
			else if (stageName == "tesh")
			{
				program.tessellationEvaluationPath = relativePath;
			}
			else if (stageName == "gsh")
			{
				program.geometryPath = relativePath;
			}
			else if (stageName == "fsh")
			{
				program.fragmentPath = relativePath;
			}
			else if (stageName == "csh")
			{
				program.computePath = relativePath;
			}
		}

		worlds = worldSet.values();
		std::sort(worlds.begin(), worlds.end());
		std::sort(programs.begin(), programs.end(), [](const ShaderPackProgram& left, const ShaderPackProgram& right)
		{
			if (left.world != right.world)
			{
				return left.world < right.world;
			}
			return left.name < right.name;
		});
		return true;
	}

	bool ShaderPackSource::NormalizeArchivePath(QString path, QString& normalizedPath)
	{
		path.replace('\\', '/');
		while (path.startsWith("./"))
		{
			path.remove(0, 2);
		}
		if (path.startsWith('/') || path.contains(':'))
		{
			return false;
		}

		normalizedPath = QDir::cleanPath(path);
		if (normalizedPath == "." || normalizedPath == ".." || normalizedPath.startsWith("../"))
		{
			return false;
		}
		return true;
	}
}
