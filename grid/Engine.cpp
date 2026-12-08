#include "Engine.h"

#include <grid-content/contentServer/corba/client/ClientImplementation.h>
#include <grid-content/contentServer/http/client/ClientImplementation.h>
#include "grid-content/contentServer/postgresql/PostgresqlImplementation.h"
#include <grid-content/dataServer/corba/client/ClientImplementation.h>
#include <grid-content/queryServer/corba/client/ClientImplementation.h>
#include <grid-files/common/CoordinateConversions.h>
#include <grid-files/common/GeneralFunctions.h>
#include <grid-files/common/GraphFunctions.h>
#include <grid-files/common/ImageFunctions.h>
#include <grid-files/common/ImagePaint.h>
#include <grid-files/common/BitLine.h>
#include <grid-files/common/MemoryMapper.h>
#include <grid-files/common/ShowFunction.h>
#include <grid-files/grid/ValueCache.h>
#include <grid-files/identification/GridDef.h>
#include <grid-files/map/Topography.h>
#include <macgyver/AnsiEscapeCodes.h>
#include <macgyver/Exception.h>
#include <macgyver/StringConversion.h>
#include <macgyver/ThreadName.h>
#include <macgyver/TimeFormatter.h>
#include <spine/Convenience.h>
#include <spine/Reactor.h>
#include <algorithm>
#include <chrono>
#include <functional>
#include <iterator>
#include <memory>
#include <random>
#include <sstream>
#include <thread>
#include <vector>
#include <unistd.h>

#include <unordered_set>

#include "Browser.h"

#define FUNCTION_TRACE FUNCTION_TRACE_OFF

#define CONTENT_SERVER_SESSION_ID 111111111
#define DATA_SERVER_SESSION_ID 222222222



namespace SmartMet
{
namespace Engine
{
namespace Grid
{
namespace
{
void* gridEngine_updateThread(void* arg)
{
  Fmi::set_thread_name("upd-grid");
  auto* engine = static_cast<Engine*>(arg);

  // An error in the background updates used to call exit(-1), which stopped
  // the whole server. Report it and restart the updates after a pause instead.
  while (true)
  {
    try
    {
      engine->updateProcessing();
      return nullptr;
    }
    catch (...)
    {
      Fmi::Exception exception(BCP, "Grid engine update failed, retrying in 10 seconds", nullptr);
      exception.printError();
    }

    for (int i = 0; i < 10; i++)
    {
      if (Spine::Reactor::isShuttingDown())
        return nullptr;
      std::this_thread::sleep_for(std::chrono::seconds(1));
    }
  }
}

/*! \brief Set the grid information of the geometry to the metadata. */

void setGeometryMetaData(MetaData& metaData,T::GeometryId geometryId)
{
  auto g = Identification::gridDef.getGrib2DefinitionByGeometryId(geometryId);
  if (g)
  {
    metaData.xNumber = g->getGridColumnCount();
    metaData.yNumber = g->getGridRowCount();
    g->getGridLatLonArea(metaData.latlon_topLeft,metaData.latlon_topRight,metaData.latlon_bottomLeft,metaData.latlon_bottomRight);
    metaData.projectionId = g->getGridProjection();
    metaData.projectionName = T::get_gridProjectionString(metaData.projectionId);

    metaData.wkt = g->getWKT();
    metaData.proj4 = g->getProj4();
  }
}



/*! \brief Set the parameter definitions of the parameter keys to the metadata. */

void setParameterMetaData(MetaData& metaData,const std::set<std::string>& paramKeyList)
{
  metaData.parameters.reserve(paramKeyList.size());
  for (const auto& pk : paramKeyList)
  {
    Identification::FmiParameterDef paramDef;
    if (Identification::gridDef.getFmiParameterDefByName(pk, paramDef))
    {
      Parameter param;
      param.parameterId = paramDef.mFmiParameterId;
      param.parameterName = paramDef.mParameterName;
      param.parameterUnits = paramDef.mParameterUnits;
      param.parameterDescription = paramDef.mParameterDescription;

      metaData.parameters.push_back(param);
    }
  }
}


/*! \brief Joins the strings with ',' separators. */

std::string joinStrings(const std::set<std::string>& list)
{
  std::ostringstream output;
  for (auto pp = list.begin(); pp != list.end(); ++pp)
  {
    if (pp != list.begin())
      output << ",";

    output << *pp;
  }
  return output.str();
}



/*! \brief Sets the analysis, min, max and modification time columns (3..6) of a generation info row. */

void setGenerationTimes(Spine::Table& table,uint row,const std::string& analysisTime,const std::string& firstTime,const std::string& lastTime,
    time_t modificationTime,const std::string& timeFormat,const Fmi::TimeFormatter* timeFormatter)
{
  if (!timeFormat.empty()  &&  strcasecmp(timeFormat.c_str(),"ISO") != 0  && timeFormatter)
  {
    // Analysis time
    Fmi::DateTime aTime = toTimeStamp(analysisTime);
    table.set(3, row, timeFormatter->format(aTime));

    // Min time
    Fmi::DateTime fTime = toTimeStamp(firstTime);
    table.set(4, row, timeFormatter->format(fTime));

    // Max time
    Fmi::DateTime lTime = toTimeStamp(lastTime);
    table.set(5, row, timeFormatter->format(lTime));

    // Modification time
    Fmi::DateTime mTime = toTimeStamp(utcTimeFromTimeT(modificationTime));
    table.set(6, row, timeFormatter->format(mTime));
  }
  else
  {
    // Analysis time
    table.set(3, row, analysisTime);

    // Min time
    table.set(4, row, firstTime);

    // Max time
    table.set(5, row, lastTime);

    // Modification time
    table.set(6, row, utcTimeFromTimeT(modificationTime));
  }
}
}  // namespace

/*! \brief Engine: Constructor. */

Engine::Engine(const char* theConfigFile)
{
  FUNCTION_TRACE
  try
  {
    const char* configAttribute[] =
    {
        "smartmet.library.grid-files.configFile",
        "smartmet.library.grid-files.cache.numOfGrids",
        "smartmet.library.grid-files.cache.maxSizeInMegaBytes",

        "smartmet.engine.grid.enabled",

        "smartmet.engine.grid.content-server.processing-log.enabled",
        "smartmet.engine.grid.content-server.processing-log.file",
        "smartmet.engine.grid.content-server.processing-log.maxSize",
        "smartmet.engine.grid.content-server.processing-log.truncateSize",
        "smartmet.engine.grid.content-server.debug-log.enabled",
        "smartmet.engine.grid.content-server.debug-log.file",
        "smartmet.engine.grid.content-server.debug-log.maxSize",
        "smartmet.engine.grid.content-server.debug-log.truncateSize",

        "smartmet.engine.grid.data-server.remote",
        "smartmet.engine.grid.data-server.ior",
        "smartmet.engine.grid.data-server.grid-storage.directory",
        "smartmet.engine.grid.data-server.processing-log.enabled",
        "smartmet.engine.grid.data-server.processing-log.file",
        "smartmet.engine.grid.data-server.processing-log.maxSize",
        "smartmet.engine.grid.data-server.processing-log.truncateSize",
        "smartmet.engine.grid.data-server.debug-log.enabled",
        "smartmet.engine.grid.data-server.debug-log.file",
        "smartmet.engine.grid.data-server.debug-log.maxSize",
        "smartmet.engine.grid.data-server.debug-log.truncateSize",

        "smartmet.engine.grid.query-server.remote",
        "smartmet.engine.grid.query-server.ior",
        "smartmet.engine.grid.query-server.producerFile",
        "smartmet.engine.grid.query-server.producerMappingFiles",
        "smartmet.engine.grid.query-server.luaFiles",
        "smartmet.engine.grid.query-server.mappingTargetKeyType",
        "smartmet.engine.grid.query-server.mappingFiles",
        "smartmet.engine.grid.query-server.mappingUpdateFile.fmi",
        "smartmet.engine.grid.query-server.mappingUpdateFile.newbase",
        "smartmet.engine.grid.query-server.aliasFiles",
        "smartmet.engine.grid.query-server.processing-log.enabled",
        "smartmet.engine.grid.query-server.processing-log.file",
        "smartmet.engine.grid.query-server.processing-log.maxSize",
        "smartmet.engine.grid.query-server.processing-log.truncateSize",
        "smartmet.engine.grid.query-server.debug-log.enabled",
        "smartmet.engine.grid.query-server.debug-log.file",
        "smartmet.engine.grid.query-server.debug-log.maxSize",
        "smartmet.engine.grid.query-server.debug-log.truncateSize",
        nullptr
    };

    mEnabled = true;
    mMemoryMapper_enabled = false;
    mMemoryMapper_premapEnabled = true;
    mMemoryMapper_maxProcessingThreads = 30;
    mMemoryMapper_maxMessages = 100000;
    mMemoryMapper_pageCacheSize = 2000000;
    mMemoryMapper_fileHandleLimit = 10000;
    mConfigurationFile_name = theConfigFile;
    mConfigurationFile_checkTime = time(nullptr) + 120;
    mConfigurationFile_modificationTime = getFileModificationTime(mConfigurationFile_name.c_str());
    mLevelInfoList_lastUpdate = 0;
    mProducerInfoList_updateTime = 0;
    mContentCacheEnabled = true;
    mRequestForwardEnabled = false;
    mContentServerStartTime = 0;
    mShutdownRequested = false;
    mShutdownFinished = false;

    mFileCache_enabled = false;
    mFileCache_directory = "/tmp";

    mContentServerProcessingLogEnabled = false;
    mContentServerDebugLogEnabled = false;
    mDataServerProcessingLogEnabled = false;
    mDataServerDebugLogEnabled = false;
    mQueryServerProcessingLogEnabled = false;
    mQueryServerDebugLogEnabled = false;
    mParameterMappingDefinitions_updateTime = 0;
    mParameterMappingDefinitions_autoFileKeyType = T::ParamKeyTypeValue::FMI_NAME;

    mDataServerRemote = false;
    mDataServerCleanupAge = 24*3600;
    mDataServerMaxRectangleValues = 100000000;
    mDataServerCleanupInterval = 600;
    mContentServerProcessingLogMaxSize = 10000000;
    mContentServerProcessingLogTruncateSize = 5000000;
    mContentServerDebugLogMaxSize = 10000000;
    mContentServerDebugLogTruncateSize = 5000000;
    mDataServerProcessingLogMaxSize = 10000000;
    mDataServerProcessingLogTruncateSize = 5000000;
    mDataServerDebugLogMaxSize = 10000000;
    mDataServerDebugLogTruncateSize = 5000000;
    mDataServerMethodsEnabled = false;
    mQueryServerRemote = false;
    mQueryServerProcessingLogMaxSize = 10000000;
    mQueryServerProcessingLogTruncateSize = 50000000;
    mQueryServerDebugLogMaxSize = 10000000;
    mQueryServerDebugLogTruncateSize = 5000000;
    mQueryServerContentCache_maxRecordsPerThread = 500000;
    mQueryServerContentCache_clearInterval = 3600 * 24 * 3;
    mQueryServerContentSearchCache_maxRecordsPerThread = 500000;
    mQueryServerContentSearchCache_clearInterval = 3600 * 24 * 3;
    mQueryServerCheckGeometryStatus = false;
    mContentSwapEnabled = false;
    mFileCacheMaxWaitTime = 0;
    mFileCacheMaxFirstWaitTime = 0;
    mContentUpdateInterval = 180;
    mEventGapWaitTime = 30;
    mMetadataCheckInterval = 600;
    mDataServerEventGapWaitTime = 30;
    mBrowserEnabled = true;
    mBrowserFlags = 0;

    mCacheType = "memory";
    mCacheDir = "/tmp";
    mNumOfCachedGrids = 10000;
    mMaxSizeOfCachedGridsInMegaBytes = 10000;

    mContentServerCacheImplementation = nullptr;
    mContentServerMergeImplementation = nullptr;
    mDataServerImplementation = nullptr;
    mThread = 0;

    mParameterTable = std::make_shared<Spine::Table>();

    ConfigurationFile configurationFile;
    configurationFile.readFile(mConfigurationFile_name);

    configurationFile.getAttributeValue("smartmet.engine.grid.enabled", mEnabled);
    if (!mEnabled)
    {
      std::cout << ANSI_FG_RED << "**** Grid-engine configuration: Engine usage disabled!" << ANSI_FG_DEFAULT << std::endl;
      return;
    }

    uint slen = configurationFile.getArraySize("smartmet.engine.grid.content-server.content-source");

    uint t = 0;
    while (configAttribute[t] != nullptr)
    {
      if (!configurationFile.findAttribute(configAttribute[t]))
      {
        Fmi::Exception exception(BCP, "Missing configuration attribute!");
        exception.addParameter("File", theConfigFile);
        exception.addParameter("Attribute", configAttribute[t]);
        throw exception;
      }
      t++;
    }

    configurationFile.getAttributeValue("smartmet.engine.grid.contour.threads", mContourThreads);

    configurationFile.getAttributeValue("smartmet.library.grid-files.configFile", mGridConfigFile);
    configurationFile.getAttributeValue("smartmet.library.grid-files.memoryMapper.enabled", mMemoryMapper_enabled);
    configurationFile.getAttributeValue("smartmet.library.grid-files.memoryMapper.accessFile", mMemoryMapper_accessFile);
    configurationFile.getAttributeValue("smartmet.library.grid-files.memoryMapper.premapEnabled", mMemoryMapper_premapEnabled);
    configurationFile.getAttributeValue("smartmet.library.grid-files.memoryMapper.maxProsessingThreads", mMemoryMapper_maxProcessingThreads);
    configurationFile.getAttributeValue("smartmet.library.grid-files.memoryMapper.maxMessages", mMemoryMapper_maxMessages);
    configurationFile.getAttributeValue("smartmet.library.grid-files.memoryMapper.pageCacheSize", mMemoryMapper_pageCacheSize);
    configurationFile.getAttributeValue("smartmet.library.grid-files.memoryMapper.fileHandleLimit", mMemoryMapper_fileHandleLimit);

    configurationFile.getAttributeValue("smartmet.library.grid-files.cache.type", mCacheType);

    // "filesystem" is accepted as an alias of "filesys". Any other value used to
    // select the memory cache silently.
    if (strcasecmp(mCacheType.c_str(), "filesystem") == 0)
      mCacheType = "filesys";
    if (strcasecmp(mCacheType.c_str(), "memory") != 0 && strcasecmp(mCacheType.c_str(), "filesys") != 0)
    {
      Fmi::Exception exception(BCP, "Invalid grid cache type, expecting 'memory' or 'filesys'");
      exception.addParameter("smartmet.library.grid-files.cache.type", mCacheType);
      throw exception;
    }
    configurationFile.getAttributeValue("smartmet.library.grid-files.cache.directory", mCacheDir);
    configurationFile.getAttributeValue("smartmet.library.grid-files.cache.numOfGrids", mNumOfCachedGrids);
    configurationFile.getAttributeValue("smartmet.library.grid-files.cache.maxSizeInMegaBytes", mMaxSizeOfCachedGridsInMegaBytes);

    if (slen == 0)
    {
      ContentSource rec;
      configurationFile.getAttributeValue("smartmet.engine.grid.content-server.content-source.enabled", rec.mEnabled);
      configurationFile.getAttributeValue("smartmet.engine.grid.content-server.content-source.type", rec.mType);
      configurationFile.getAttributeValue("smartmet.engine.grid.content-server.content-source.redis.address", rec.mRedisAddress);
      configurationFile.getAttributeValue("smartmet.engine.grid.content-server.content-source.redis.port", rec.mRedisPort);
      configurationFile.getAttributeValue("smartmet.engine.grid.content-server.content-source.redis.tablePrefix", rec.mRedisTablePrefix);
      configurationFile.getAttributeValue("smartmet.engine.grid.content-server.content-source.redis.secondaryAddress", rec.mRedisSecondaryAddress);
      configurationFile.getAttributeValue("smartmet.engine.grid.content-server.content-source.redis.secondaryPort", rec.mRedisSecondaryPort);
      configurationFile.getAttributeValue("smartmet.engine.grid.content-server.content-source.redis.lockEnabled", rec.mRedisLockEnabled);
      configurationFile.getAttributeValue("smartmet.engine.grid.content-server.content-source.redis.reloadRequired", rec.mRedisReloadRequired);
      configurationFile.getAttributeValue("smartmet.engine.grid.content-server.content-source.redis.password", rec.mRedisPassword);

      configurationFile.getAttributeValue("smartmet.engine.grid.content-server.content-source.postgresql.primaryConnectionString", rec.mPrimaryConnectionString);
      configurationFile.getAttributeValue("smartmet.engine.grid.content-server.content-source.postgresql.secondaryConnectionString", rec.mSecondaryConnectionString);

      configurationFile.getAttributeValue("smartmet.engine.grid.content-server.content-source.http.url", rec.mHttpUrl);

      configurationFile.getAttributeValue("smartmet.engine.grid.content-server.content-source.corba.ior", rec.mCorbaIor);

      configurationFile.getAttributeValue("smartmet.engine.grid.content-server.content-source.file.contentDir", rec.mMemoryContentDir);
      configurationFile.getAttributeValue("smartmet.engine.grid.content-server.content-source.file.eventListMaxSize", rec.mEventListMaxSize);

      mContentSources.push_back(rec);
    }
    else
    {
      for (uint t=0; t<slen; t++)
      {
        ContentSource rec;
        std::string pfx = "smartmet.engine.grid.content-server.content-source." + std::to_string(t) + ".";

        configurationFile.getAttributeValue((pfx + "enabled").c_str(), rec.mEnabled);
        configurationFile.getAttributeValue((pfx + "type").c_str(), rec.mType);
        configurationFile.getAttributeValue((pfx + "redis.address").c_str(), rec.mRedisAddress);
        configurationFile.getAttributeValue((pfx + "redis.port").c_str(), rec.mRedisPort);
        configurationFile.getAttributeValue((pfx + "redis.tablePrefix").c_str(), rec.mRedisTablePrefix);
        configurationFile.getAttributeValue((pfx + "redis.secondaryAddress").c_str(), rec.mRedisSecondaryAddress);
        configurationFile.getAttributeValue((pfx + "redis.secondaryPort").c_str(), rec.mRedisSecondaryPort);
        configurationFile.getAttributeValue((pfx + "redis.lockEnabled").c_str(), rec.mRedisLockEnabled);
        configurationFile.getAttributeValue((pfx + "redis.reloadRequired").c_str(), rec.mRedisReloadRequired);
        configurationFile.getAttributeValue((pfx + "redis.password").c_str(), rec.mRedisPassword);
        configurationFile.getAttributeValue((pfx + "postgresql.primaryConnectionString").c_str(), rec.mPrimaryConnectionString);
        configurationFile.getAttributeValue((pfx + "postgresql.secondaryConnectionString").c_str(), rec.mSecondaryConnectionString);
        configurationFile.getAttributeValue((pfx + "http.url").c_str(), rec.mHttpUrl);
        configurationFile.getAttributeValue((pfx + "corba.ior").c_str(), rec.mCorbaIor);
        configurationFile.getAttributeValue((pfx + "file.contentDir").c_str(), rec.mMemoryContentDir);
        configurationFile.getAttributeValue((pfx + "file.eventListMaxSize").c_str(), rec.mEventListMaxSize);

        mContentSources.push_back(rec);
      }
    }


    configurationFile.getAttributeValue("smartmet.engine.grid.content-server.cache.enabled", mContentCacheEnabled);
    configurationFile.getAttributeValue("smartmet.engine.grid.content-server.cache.requestForwardEnabled", mRequestForwardEnabled);

    configurationFile.getAttributeValue("smartmet.engine.grid.content-server.cache.contentSwapEnabled", mContentSwapEnabled);
    configurationFile.getAttributeValue("smartmet.engine.grid.content-server.cache.fileCache.maxFirstWaitTime", mFileCacheMaxFirstWaitTime);
    configurationFile.getAttributeValue("smartmet.engine.grid.content-server.cache.fileCache.maxWaitTime", mFileCacheMaxWaitTime);
    configurationFile.getAttributeValue("smartmet.engine.grid.content-server.cache.contentUpdateInterval", mContentUpdateInterval);
    configurationFile.getAttributeValue("smartmet.engine.grid.content-server.cache.eventGapWaitTime", mEventGapWaitTime);

    configurationFile.getAttributeValue("smartmet.engine.grid.metadataCheckInterval", mMetadataCheckInterval);

    configurationFile.getAttributeValue("smartmet.engine.grid.content-server.processing-log.enabled", mContentServerProcessingLogEnabled);
    configurationFile.getAttributeValue("smartmet.engine.grid.content-server.processing-log.file", mContentServerProcessingLogFile);
    configurationFile.getAttributeValue("smartmet.engine.grid.content-server.processing-log.maxSize", mContentServerProcessingLogMaxSize);
    configurationFile.getAttributeValue("smartmet.engine.grid.content-server.processing-log.truncateSize", mContentServerProcessingLogTruncateSize);
    configurationFile.getAttributeValue("smartmet.engine.grid.content-server.debug-log.enabled", mContentServerDebugLogEnabled);
    configurationFile.getAttributeValue("smartmet.engine.grid.content-server.debug-log.file", mContentServerDebugLogFile);
    configurationFile.getAttributeValue("smartmet.engine.grid.content-server.debug-log.maxSize", mContentServerDebugLogMaxSize);
    configurationFile.getAttributeValue("smartmet.engine.grid.content-server.debug-log.truncateSize", mContentServerDebugLogTruncateSize);

    configurationFile.getAttributeValue("smartmet.engine.grid.data-server.remote", mDataServerRemote);
    configurationFile.getAttributeValue("smartmet.engine.grid.data-server.ior", mDataServerIor);

    // These settings are used when the data server is embedded into the grid engine.
    configurationFile.getAttributeValue("smartmet.engine.grid.data-server.grid-storage.directory", mDataServerGridDirectory);
    configurationFile.getAttributeValue("smartmet.engine.grid.data-server.grid-storage.clean-up.age", mDataServerCleanupAge);
    configurationFile.getAttributeValue("smartmet.engine.grid.data-server.grid-storage.clean-up.checkInterval", mDataServerCleanupInterval);

    configurationFile.getAttributeValue("smartmet.engine.grid.data-server.fileCache.enabled", mFileCache_enabled);
    configurationFile.getAttributeValue("smartmet.engine.grid.data-server.fileCache.directory", mFileCache_directory);
    configurationFile.getAttributeValue("smartmet.engine.grid.data-server.maxRectangleValues", mDataServerMaxRectangleValues);
    // The content cache's wait time unless the data server has its own
    mDataServerEventGapWaitTime = mEventGapWaitTime;
    configurationFile.getAttributeValue("smartmet.engine.grid.data-server.eventGapWaitTime", mDataServerEventGapWaitTime);

    configurationFile.getAttributeValue("smartmet.engine.grid.data-server.processing-log.enabled", mDataServerProcessingLogEnabled);
    configurationFile.getAttributeValue("smartmet.engine.grid.data-server.processing-log.file", mDataServerProcessingLogFile);
    configurationFile.getAttributeValue("smartmet.engine.grid.data-server.processing-log.maxSize", mDataServerProcessingLogMaxSize);
    configurationFile.getAttributeValue("smartmet.engine.grid.data-server.processing-log.truncateSize", mDataServerProcessingLogTruncateSize);
    configurationFile.getAttributeValue("smartmet.engine.grid.data-server.debug-log.enabled", mDataServerDebugLogEnabled);
    configurationFile.getAttributeValue("smartmet.engine.grid.data-server.debug-log.file", mDataServerDebugLogFile);
    configurationFile.getAttributeValue("smartmet.engine.grid.data-server.debug-log.maxSize", mDataServerDebugLogMaxSize);
    configurationFile.getAttributeValue("smartmet.engine.grid.data-server.debug-log.truncateSize", mDataServerDebugLogTruncateSize);

    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.remote", mQueryServerRemote);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.ior", mQueryServerIor);

    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.contentCache.maxRecordsPerThread", mQueryServerContentCache_maxRecordsPerThread);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.contentCache.clearInterval", mQueryServerContentCache_clearInterval);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.contentSearchCache.maxRecordsPerThread", mQueryServerContentSearchCache_maxRecordsPerThread);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.contentSearchCache.clearInterval", mQueryServerContentSearchCache_clearInterval);

    // These settings are used when the query server is embedded into the grid engine.
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.producerFile", mProducerSearchList_filename);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.heightConversionFile", mHeightConversionFile);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.producerMappingFiles", mProducerMappingDefinitions_filenames);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.producerStatusFile", mProducerStatusFile);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.checkGeometryStatus",mQueryServerCheckGeometryStatus);

    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.processing-log.enabled", mQueryServerProcessingLogEnabled);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.processing-log.file", mQueryServerProcessingLogFile);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.processing-log.maxSize", mQueryServerProcessingLogMaxSize);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.processing-log.truncateSize", mQueryServerProcessingLogTruncateSize);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.debug-log.enabled", mQueryServerDebugLogEnabled);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.debug-log.file", mQueryServerDebugLogFile);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.debug-log.maxSize", mQueryServerDebugLogMaxSize);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.debug-log.truncateSize", mQueryServerDebugLogTruncateSize);

    int tmp = 0;
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.mappingTargetKeyType", tmp);
    mParameterMappingDefinitions_autoFileKeyType = C_UCHAR(tmp);

    std::vector<std::string> vec;
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.mappingLevelSimplification", vec);
    for (auto& it : vec)
      mParameterMapping_simplifiedLevelIdSet.insert(toInt32(it.c_str()));

    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.mappingUpdateFile.fmi", mParameterMappingDefinitions_autoFile_fmi);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.mappingUpdateFile.newbase", mParameterMappingDefinitions_autoFile_newbase);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.mappingUpdateFile.netCdf", mParameterMappingDefinitions_autoFile_netCdf);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.mappingFiles", mParameterMappingDefinitions_filenames);

    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.unitConversionFile", mUnitConversionFile);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.mappingAliasFiles",mParameterMappingAliasDefinitions_filenames);

    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.aliasFiles", mParameterAliasDefinitions_filenames);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.luaFiles", mQueryServerLuaFiles);
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.dataServerMethodsEnabled",mDataServerMethodsEnabled);

    configurationFile.getAttributeValue("smartmet.engine.grid.browser.enabled", mBrowserEnabled);
    configurationFile.getAttributeValue("smartmet.engine.grid.browser.flags", mBrowserFlags);


    // Initializing information that is needed for identifying the content of the grid files.

    SmartMet::Identification::gridDef.init(mGridConfigFile.c_str());
    Map::topography.init(mGridConfigFile.c_str(),true,true,true);
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Constructor failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}



/*! \brief Engine: Destructor. */

Engine::~Engine()
{
  FUNCTION_TRACE
  try
  {
    for (auto& mDataServer_client : mDataServer_clients)
      delete mDataServer_client;

    if (mEnabled && !mShutdownFinished) {
      std::cout << __PRETTY_FUNCTION__ << ": an attempt to destroy Grid engine before"
                    << " is shutdown is complete" << std::endl;
        abort();
    }
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.printError();
  }
}



/*! \brief Engine: Init. */

void Engine::init()
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
    {
      ContentServer_sptr contentServer(new ContentServer::ServiceInterface());
      contentServer->setEnabled(false);
      mContentServers.push_back(contentServer);

      mDataServer = std::make_shared<DataServer::ServiceInterface>();
      mDataServer->setEnabled(false);

      mQueryServer = std::make_shared<QueryServer::ServiceInterface>();
      mQueryServer->setEnabled(false);

      return;
    }

    initMemoryMapper();
    clearMappings();

    ContentServer::ServiceInterface* cServer = initContentSources();
    cServer = initContentCache(cServer);
    DataServer::ServiceInterface* dServer = initDataServerImpl(cServer);
    QueryServer::ServiceInterface* qServer = initQueryServerImpl(cServer, dServer);
    initLogs(cServer, dServer, qServer);

    // Waiting until content server is ready (i.e. all requested files are cached)
    while (!mShutdownRequested  &&  !Spine::Reactor::isShuttingDown()  &&  !cServer->isReady())
      boost::this_thread::sleep(boost::posix_time::seconds(1));

    if (mShutdownRequested  ||  Spine::Reactor::isShuttingDown())
      return;

    updateProducerAndGenerationList();
    updateMappings();

    mProducerMappingDefinitions.init(mProducerMappingDefinitions_filenames, true);
    mParameterAliasDefinitions.init(mParameterAliasDefinitions_filenames);

    mBrowser.init(mConfigurationFile_name.c_str(), this);
    mBrowser.setFlags(mBrowserFlags);

    // Register admin requests if reactor instance is available
    Spine::Reactor* reactor  = Spine::Reactor::instance;
    if (reactor)
    {
      using AdminRequestAccess = Spine::Reactor::AdminRequestAccess;

      reactor->addAdminTableRequestHandler(
        this,
        "gridgenerations",
        AdminRequestAccess::Public,
        std::bind(&Engine::requestGridGenerationInfo, this, std::placeholders::_2),
        "Grid generations");

      reactor->addAdminTableRequestHandler(
        this,
        "gridgenerationsqd",
        AdminRequestAccess::Public,
        std::bind(&Engine::requestGridQdGenerationInfo, this, std::placeholders::_2),
        "Grid newbase generations");

      reactor->addAdminTableRequestHandler(
        this,
        "gridproducers",
        AdminRequestAccess::Public,
        std::bind(&Engine::requestGridProducerInfo, this, std::placeholders::_2),
        "Grid producers");

      reactor->addAdminTableRequestHandler(
        this,
        "gridparameters",
        AdminRequestAccess::Public,
        std::bind(&Engine::requestGridParameterInfo, this, std::placeholders::_2),
        "Grid parameters");

      reactor->addAdminTableRequestHandler(
        this,
        "gridmappingupdates",
        AdminRequestAccess::Public,
        std::bind(&Engine::requestGridMappingUpdates, this, std::placeholders::_2),
        "Parameter mappings in the automatically updated mapping files");
    }

    startUpdateProcessing();
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}




/*! \brief Engine: Apply memory-mapper configuration from member fields. */

void Engine::initMemoryMapper()
{
  try
  {
    if (!mMemoryMapper_accessFile.empty())
      memoryMapper.setAccessFile(mMemoryMapper_accessFile.c_str());


    memoryMapper.setMaxProcessingThreads(mMemoryMapper_maxProcessingThreads);
    memoryMapper.setMaxMessages(mMemoryMapper_maxMessages);
    memoryMapper.setPageCacheSize(mMemoryMapper_pageCacheSize);
    memoryMapper.setFileHandleLimit(mMemoryMapper_fileHandleLimit);
    memoryMapper.setPremapEnabled(mMemoryMapper_premapEnabled);
    memoryMapper.setEnabled(mMemoryMapper_enabled);
  }
  catch (...)
  {
    throw Fmi::Exception(BCP,"Operation failed!",nullptr);
  }
}




/*! \brief Engine: Build one ContentServer per configured mContentSources entry; returns the last one. */

ContentServer::ServiceInterface* Engine::initContentSources()
{
  try
  {
    ContentServer::ServiceInterface* cServer = nullptr;

    for (auto& mContentSource : mContentSources)
    {
      if (mContentSource.mEnabled)
      {
        if (mContentSource.mType == "redis")
        {
          auto* redis = new ContentServer::RedisImplementation();
          redis->init(mContentSource.mRedisAddress.c_str(), mContentSource.mRedisPort, mContentSource.mRedisTablePrefix.c_str(),
              mContentSource.mRedisSecondaryAddress.c_str(), mContentSource.mRedisSecondaryPort,
              mContentSource.mRedisLockEnabled, mContentSource.mRedisReloadRequired, mContentSource.mRedisPassword.c_str());

          ContentServer_sptr contentServer(redis);
          mContentServers.push_back(contentServer);

          cServer = redis;
        }
        else if (mContentSource.mType == "postgresql")
        {
          auto* postgres = new ContentServer::PostgresqlImplementation();
          postgres->init(mContentSource.mPrimaryConnectionString.c_str(),mContentSource.mSecondaryConnectionString.c_str(),false);

          ContentServer_sptr contentServer(postgres);
          mContentServers.push_back(contentServer);
          cServer = postgres;
        }
        else if (mContentSource.mType == "corba")
        {
          auto* client = new ContentServer::Corba::ClientImplementation();
          client->init(mContentSource.mCorbaIor);

          ContentServer_sptr contentServer(client);
          mContentServers.push_back(contentServer);
          cServer = client;
        }
        else if (mContentSource.mType == "http")
        {
          auto* client = new ContentServer::HTTP::ClientImplementation();
          client->init(mContentSource.mHttpUrl);

          ContentServer_sptr contentServer(client);
          mContentServers.push_back(contentServer);
          cServer = client;
        }
        else if (mContentSource.mType == "file")
        {
          bool eventstEnabled = true;
          if (mContentSource.mEventListMaxSize == 0)
          {
            eventstEnabled = false;
            mContentCacheEnabled = false;
          }

          auto* memoryImplementation = new ContentServer::MemoryImplementation();
          memoryImplementation->init(true, false, true, eventstEnabled, mContentSource.mMemoryContentDir, 0);
          memoryImplementation->setEventListMaxLength(mContentSource.mEventListMaxSize);

          ContentServer_sptr contentServer(memoryImplementation);
          mContentServers.push_back(contentServer);
          cServer = memoryImplementation;
        }
        else
        {
          Fmi::Exception exception(BCP, "Unknown content source type!");
          exception.addParameter("Content source type", mContentSource.mType);
          throw exception;
        }
      }
    }
    // Return the first source: that is also the server getContentServer_sptr() hands to the
    // plugins when the content cache is disabled, so the local data and query servers must
    // use the same one. (Previously the last source was returned here.)
    if (!mContentServers.empty())
      cServer = mContentServers.front().get();

    return cServer;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP,"Operation failed!",nullptr);
  }
}




/*! \brief Engine: Wrap a single content source in a CacheImplementation, or build a MergeImplementation; returns the active cServer. */

ContentServer::ServiceInterface* Engine::initContentCache(ContentServer::ServiceInterface* cServer)
{
  try
  {
    if (!mContentCacheEnabled && mContentServers.size() > 1)
    {
      std::cout << ANSI_FG_RED << "**** Grid-engine configuration: " << mContentServers.size()
                << " content sources but the content cache is disabled; only the first source is used"
                << ANSI_FG_DEFAULT << std::endl;
    }

    if (mContentCacheEnabled)
    {
      if (mContentSources.size() == 1)
      {
        mContentServerCacheImplementation = new ContentServer::CacheImplementation();
        mContentServerCacheImplementation->setRequestForwardEnabled(mRequestForwardEnabled);
        mContentServerCacheImplementation->setContentSwap(mContentSwapEnabled,mFileCacheMaxFirstWaitTime,mFileCacheMaxWaitTime);
        mContentServerCacheImplementation->setContentUpdateInterval(mContentUpdateInterval);
        mContentServerCacheImplementation->setEventGapWaitTime(mEventGapWaitTime);
        mContentServerCacheImplementation->init(CONTENT_SERVER_SESSION_ID,DATA_SERVER_SESSION_ID,cServer);

        mContentServerCache.reset(mContentServerCacheImplementation);
        mContentServerCacheImplementation->startEventProcessing();
        cServer = mContentServerCacheImplementation;
      }
      else
      {
        mContentServerMergeImplementation = new ContentServer::MergeImplementation();
        mContentServerMergeImplementation->setContentSwap(mFileCacheMaxFirstWaitTime,mFileCacheMaxWaitTime);
        mContentServerMergeImplementation->setContentUpdateInterval(mContentUpdateInterval);
        mContentServerMergeImplementation->setEventGapWaitTime(mEventGapWaitTime);
        mContentServerMergeImplementation->init(CONTENT_SERVER_SESSION_ID,DATA_SERVER_SESSION_ID,mContentServers);
        mContentServerCache.reset(mContentServerMergeImplementation);
        mContentServerMergeImplementation->startEventProcessing();
        cServer = mContentServerMergeImplementation;
      }
    }
    return cServer;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP,"Operation failed!",nullptr);
  }
}




/*! \brief Engine: Build the local DataServer impl (or a CORBA client) and initialise the grid value cache. */

DataServer::ServiceInterface* Engine::initDataServerImpl(ContentServer::ServiceInterface* cServer)
{
  try
  {
    DataServer::ServiceInterface* dServer = nullptr;

    if (mDataServerRemote && mDataServerIor.length() <= 50)
    {
      Fmi::Exception exception(BCP, "Remote data server requested but the IOR is missing or invalid!");
      exception.addParameter("Setting", "smartmet.engine.grid.data-server.ior");
      throw exception;
    }

    if (mDataServerRemote)
    {
      auto* client = new DataServer::Corba::ClientImplementation();
      client->init(mDataServerIor);

      mDataServer.reset(client);
      dServer = client;
    }
    else
    {
      mDataServerImplementation = new DataServer::ServiceImplementation();
      mDataServerImplementation->init(DATA_SERVER_SESSION_ID, 0, "NotRegistered", "NotRegistered", mDataServerGridDirectory, cServer);
      mDataServerImplementation->setCleanup(mDataServerCleanupAge,mDataServerCleanupInterval);
      mDataServerImplementation->setFileCache(mFileCache_enabled,mFileCache_directory.c_str());
      mDataServerImplementation->setMaxRectangleValues(mDataServerMaxRectangleValues);
      mDataServerImplementation->setEventGapWaitTime(mDataServerEventGapWaitTime);


      mDataServer.reset(mDataServerImplementation);
      mDataServerImplementation->startEventProcessing();
      mDataServerImplementation->startCacheProcessing();

      dServer = mDataServerImplementation;

      if (strcasecmp(mCacheType.c_str(),"filesys") == 0)
      {
        SmartMet::GRID::valueCache.setCacheDir(mCacheDir.c_str());
        SmartMet::GRID::valueCache.init(mNumOfCachedGrids, mMaxSizeOfCachedGridsInMegaBytes,true);
      }
      else
      {
        SmartMet::GRID::valueCache.init(mNumOfCachedGrids, mMaxSizeOfCachedGridsInMegaBytes);
      }
    }
    return dServer;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP,"Operation failed!",nullptr);
  }
}




/*! \brief Engine: Build the local QueryServer impl (or a CORBA client). */

QueryServer::ServiceInterface* Engine::initQueryServerImpl(ContentServer::ServiceInterface* cServer, DataServer::ServiceInterface* dServer)
{
  try
  {
    QueryServer::ServiceInterface* qServer = nullptr;

    if (mQueryServerRemote && mQueryServerIor.length() <= 50)
    {
      Fmi::Exception exception(BCP, "Remote query server requested but the IOR is missing or invalid!");
      exception.addParameter("Setting", "smartmet.engine.grid.query-server.ior");
      throw exception;
    }

    if (mQueryServerRemote)
    {
      auto* client = new QueryServer::Corba::ClientImplementation();
      client->init(mQueryServerIor);
      mQueryServer.reset(client);
      qServer = client;
    }
    else
    {
      auto* server = new QueryServer::ServiceImplementation();
      server->init(cServer, dServer, mGridConfigFile, mHeightConversionFile,
          mParameterMappingDefinitions_filenames,mUnitConversionFile,mParameterMappingAliasDefinitions_filenames,
          mParameterAliasDefinitions_filenames, mProducerSearchList_filename,
          mProducerMappingDefinitions_filenames, mQueryServerLuaFiles,mQueryServerCheckGeometryStatus,mDataServerMethodsEnabled);

      server->initContentCache(mQueryServerContentCache_maxRecordsPerThread,mQueryServerContentCache_clearInterval);
      server->initContentSearchCache(mQueryServerContentSearchCache_maxRecordsPerThread,mQueryServerContentSearchCache_clearInterval);

      qServer = server;

      mQueryServer.reset(server);
    }
    return qServer;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP,"Operation failed!",nullptr);
  }
}




/*! \brief Engine: Initialise the six per-server processing/debug logs (no-op for empty file paths). */

void Engine::initLogs(ContentServer::ServiceInterface* cServer, DataServer::ServiceInterface* dServer, QueryServer::ServiceInterface* qServer)
{
  try
  {
    if (!mContentServerProcessingLogFile.empty())
    {
      mContentServerProcessingLog.init(mContentServerProcessingLogEnabled, mContentServerProcessingLogFile.c_str(), mContentServerProcessingLogMaxSize, mContentServerProcessingLogTruncateSize);
      cServer->setProcessingLog(&mContentServerProcessingLog);
    }

    if (!mContentServerDebugLogFile.empty())
    {
      mContentServerDebugLog.init(mContentServerDebugLogEnabled, mContentServerDebugLogFile.c_str(), mContentServerDebugLogMaxSize, mContentServerDebugLogTruncateSize);
      cServer->setDebugLog(&mContentServerDebugLog);
    }

    if (!mDataServerProcessingLogFile.empty())
    {
      mDataServerProcessingLog.init(mDataServerProcessingLogEnabled, mDataServerProcessingLogFile.c_str(), mDataServerProcessingLogMaxSize, mDataServerProcessingLogTruncateSize);
      dServer->setProcessingLog(&mDataServerProcessingLog);
    }

    if (!mDataServerDebugLogFile.empty())
    {
      mDataServerDebugLog.init(mDataServerDebugLogEnabled, mDataServerDebugLogFile.c_str(), mDataServerDebugLogMaxSize, mDataServerDebugLogTruncateSize);
      dServer->setDebugLog(&mDataServerDebugLog);
    }

    if (!mQueryServerProcessingLogFile.empty())
    {
      mQueryServerProcessingLog.init(mQueryServerProcessingLogEnabled, mQueryServerProcessingLogFile.c_str(), mQueryServerProcessingLogMaxSize, mQueryServerProcessingLogTruncateSize);
      qServer->setProcessingLog(&mQueryServerProcessingLog);
    }

    if (!mQueryServerDebugLogFile.empty())
    {
      mQueryServerDebugLog.init(mQueryServerDebugLogEnabled, mQueryServerDebugLogFile.c_str(), mQueryServerDebugLogMaxSize, mQueryServerDebugLogTruncateSize);
      qServer->setDebugLog(&mQueryServerDebugLog);
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP,"Operation failed!",nullptr);
  }
}





/*! \brief Engine: Check configuration. */

void Engine::checkConfiguration()
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return;

    // ### Configuration updates when the server is running.

    time_t currentTime = time(nullptr);
    if ((currentTime - mConfigurationFile_checkTime) < 30)
      return;

    mConfigurationFile_checkTime = currentTime;

    time_t tt = getFileModificationTime(mConfigurationFile_name.c_str());
    if (tt == mConfigurationFile_modificationTime)
      return;

    ConfigurationFile configurationFile;
    configurationFile.readFile(mConfigurationFile_name);

    //ContentServer_sptr contentServer = getContentServer_sptr();

    bool enabled = true;
    configurationFile.getAttributeValue("smartmet.engine.grid.enabled", enabled);
    if (mEnabled && !enabled)
    {
      // The grid-engine can be disabled when it is running. However, it cannot be enabled
      // if it is started in the disabled state.

      mEnabled = false;
      for (auto& mContentServer : mContentServers)
        mContentServer->setEnabled(false);

      mDataServer->setEnabled(false);
      mQueryServer->setEnabled(false);

      std::cout << ANSI_FG_RED << Spine::log_time_str() << " Grid-engine configuration: engine disabled" << ANSI_FG_DEFAULT << std::endl;
      return;
    }

    applyLogConfigurations(configurationFile);

    applyBrowserConfiguration(configurationFile);

    applyCleanupConfiguration(configurationFile);

    mConfigurationFile_modificationTime = tt;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Constructor failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}



/*! \brief Engine: Re-read the processing and debug log configurations of the servers. */

void Engine::applyLogConfigurations(ConfigurationFile& configurationFile)
{
  try
  {
    // ### Content server processing log
    applyLogConfiguration(configurationFile,
      "smartmet.engine.grid.content-server.processing-log",
      mContentServerProcessingLogEnabled, mContentServerProcessingLogFile,
      mContentServerProcessingLogMaxSize, mContentServerProcessingLogTruncateSize,
      mContentServerProcessingLog,
      [this](Log* l) {
        for (auto& mContentServer : mContentServers)
          if (mContentServer->getProcessingLog() == nullptr)
            mContentServer->setProcessingLog(l);
      });

    // ### Content server debug log
    applyLogConfiguration(configurationFile,
      "smartmet.engine.grid.content-server.debug-log",
      mContentServerDebugLogEnabled, mContentServerDebugLogFile,
      mContentServerDebugLogMaxSize, mContentServerDebugLogTruncateSize,
      mContentServerDebugLog,
      [this](Log* l) {
        for (auto& mContentServer : mContentServers)
          if (mContentServer->getDebugLog() == nullptr)
            mContentServer->setDebugLog(l);
      });

    // ### Data server processing log
    applyLogConfiguration(configurationFile,
      "smartmet.engine.grid.data-server.processing-log",
      mDataServerProcessingLogEnabled, mDataServerProcessingLogFile,
      mDataServerProcessingLogMaxSize, mDataServerProcessingLogTruncateSize,
      mDataServerProcessingLog,
      [this](Log* l) {
        if (mDataServer->getProcessingLog() == nullptr)
          mDataServer->setProcessingLog(l);
      });

    // ### Data server debug log
    applyLogConfiguration(configurationFile,
      "smartmet.engine.grid.data-server.debug-log",
      mDataServerDebugLogEnabled, mDataServerDebugLogFile,
      mDataServerDebugLogMaxSize, mDataServerDebugLogTruncateSize,
      mDataServerDebugLog,
      [this](Log* l) {
        if (mDataServer->getDebugLog() == nullptr)
          mDataServer->setDebugLog(l);
      });

    // ### Query server processing log
    applyLogConfiguration(configurationFile,
      "smartmet.engine.grid.query-server.processing-log",
      mQueryServerProcessingLogEnabled, mQueryServerProcessingLogFile,
      mQueryServerProcessingLogMaxSize, mQueryServerProcessingLogTruncateSize,
      mQueryServerProcessingLog,
      [this](Log* l) {
        if (mQueryServer->getProcessingLog() == nullptr)
          mQueryServer->setProcessingLog(l);
      });

    // ### Query server debug log
    applyLogConfiguration(configurationFile,
      "smartmet.engine.grid.query-server.debug-log",
      mQueryServerDebugLogEnabled, mQueryServerDebugLogFile,
      mQueryServerDebugLogMaxSize, mQueryServerDebugLogTruncateSize,
      mQueryServerDebugLog,
      [this](Log* l) {
        if (mQueryServer->getDebugLog() == nullptr)
          mQueryServer->setDebugLog(l);
      });
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Re-read the browser configuration. */

void Engine::applyBrowserConfiguration(ConfigurationFile& configurationFile)
{
  try
  {
    // ### Browser

    // The default is the same as when the engine starts

    bool browserEnabled = true;

    configurationFile.getAttributeValue("smartmet.engine.grid.browser.enabled", browserEnabled);

    if (mBrowserEnabled != browserEnabled)
    {
      mBrowserEnabled = browserEnabled;

      if (mBrowserEnabled)
        std::cout << Spine::log_time_str() << " Grid-engine configuration: Browser enabled" << std::endl;
      else
        std::cout << Spine::log_time_str() << " Grid-engine configuration: Browser disabled" << std::endl;
    }


    UInt64 browserFlags = 0;
    configurationFile.getAttributeValue("smartmet.engine.grid.browser.flags", browserFlags);

    if (mBrowserFlags != browserFlags)
    {
      std::cout << Spine::log_time_str() << " Grid-engine configuration: Browser flags changed (" << mBrowserFlags << " => " << browserFlags << ")" << std::endl;
      mBrowserFlags = browserFlags;
      mBrowser.setFlags(mBrowserFlags);
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Re-read the grid storage clean-up configuration. */

void Engine::applyCleanupConfiguration(ConfigurationFile& configurationFile)
{
  try
  {
    if (mDataServerImplementation != nullptr)
    {
      time_t cleanupAge = mDataServerCleanupAge;
      time_t cleanupInterval = mDataServerCleanupInterval;

      configurationFile.getAttributeValue("smartmet.engine.grid.data-server.grid-storage.clean-up.age",cleanupAge);
      configurationFile.getAttributeValue("smartmet.engine.grid.data-server.grid-storage.clean-up.checkInterval",cleanupInterval);

      if (cleanupAge != mDataServerCleanupAge || cleanupInterval != mDataServerCleanupInterval)
      {
        mDataServerCleanupAge = cleanupAge;
        mDataServerCleanupInterval = cleanupInterval;
        mDataServerImplementation->setCleanup(mDataServerCleanupAge,mDataServerCleanupInterval);
        std::cout << Spine::log_time_str() << " Grid-engine configuration: clean-up.age = " <<  cleanupAge << ", clean-up.interval = " << cleanupInterval << std::endl;

      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Re-read one per-server log configuration block; if it changed, reopen the log and apply it to the relevant server(s). */

void Engine::applyLogConfiguration(ConfigurationFile& configurationFile,
                                   const std::string& keyPrefix,
                                   bool& enabledMember,
                                   std::string& fileMember,
                                   int& maxSizeMember,
                                   int& truncateSizeMember,
                                   Log& log,
                                   const std::function<void(Log*)>& applyLogToServers)
{
  try
  {
    bool enabled = false;
    std::string file;
    int maxSize = 0;
    int truncateSize = 0;

    configurationFile.getAttributeValue((keyPrefix + ".enabled").c_str(), enabled);
    configurationFile.getAttributeValue((keyPrefix + ".file").c_str(), file);
    configurationFile.getAttributeValue((keyPrefix + ".maxSize").c_str(), maxSize);
    configurationFile.getAttributeValue((keyPrefix + ".truncateSize").c_str(), truncateSize);

    if (enabledMember != enabled || fileMember != file
        || maxSizeMember != maxSize || truncateSizeMember != truncateSize)
    {
      log.close();

      enabledMember = enabled;
      fileMember = file;
      maxSizeMember = maxSize;
      truncateSizeMember = truncateSize;

      log.init(enabledMember, fileMember.c_str(), maxSizeMember, truncateSizeMember);
      applyLogToServers(&log);
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Is enabled. */

bool Engine::isEnabled() const
{
  FUNCTION_TRACE
  try
  {
    return mEnabled;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Shutdown. */

void Engine::shutdown()
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return;

    memoryMapper.stopFaultHandler();

    if (mShutdownRequested.exchange(true)) {
        std::cout << __PRETTY_FUNCTION__ << " called more than once" << std::endl;
        return;
    }

    if (mEnabled && mThread)
        pthread_join(mThread, nullptr);

    std::cout << "  -- Shutdown requested (grid engine)\n";

    // Each step is guarded separately: a failing step must not prevent the remaining ones, and
    // mShutdownFinished must be set in any case, otherwise the destructor aborts.
    const auto step = [](const char* name, const std::function<void()>& func)
    {
      try
      {
        func();
      }
      catch (...)
      {
        Fmi::Exception exception(BCP, "Grid engine shutdown step failed!", nullptr);
        exception.addParameter("Step", name);
        exception.printError();
      }
    };

    if (mQueryServer)
    {
      step("query server", [this]() { mQueryServer->shutdown(); });
      boost::this_thread::sleep(boost::posix_time::seconds(1));
    }

    if (mDataServer)
    {
      step("data server", [this]() { mDataServer->shutdown(); });
      boost::this_thread::sleep(boost::posix_time::seconds(1));
    }

    if (mContentServerCache)
      step("content server cache", [this]() { mContentServerCache->shutdown(); });

    if (mContentServerMergeImplementation)
      step("content server merge", [this]() { mContentServerMergeImplementation->shutdown(); });

    for (auto& mContentServer : mContentServers)
      step("content server", [&mContentServer]() { mContentServer->shutdown(); });

    //if (mContentServer)
    //  mContentServer->shutdown();

    mShutdownFinished = true;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Browser request. */

bool Engine::browserRequest(SessionManagement::SessionInfo& session,const Spine::HTTP::Request& theRequest, Spine::HTTP::Response& theResponse)
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled || !mBrowserEnabled  || Spine::Reactor::isShuttingDown())
      return false;

    return mBrowser.requestHandler(session,theRequest, theResponse);
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Whether the admin pages may show the engine (browser.enabled). */

bool Engine::isBrowserEnabled() const
{
  return mBrowserEnabled;
}

/*! \brief Engine: The capability flags of the admin pages (browser.flags, Browser::Flags). */

UInt64 Engine::getBrowserFlags() const
{
  return mBrowserFlags;
}

/*! \brief Engine: Browser content. */

void Engine::browserContent(const SessionManagement::SessionInfo& session,std::ostringstream& output)
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled || !mBrowserEnabled || Spine::Reactor::isShuttingDown())
      return;

    mBrowser.browserContent(session,output);
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Execute query. */

int Engine::executeQuery(QueryServer::Query& query) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return QueryServer::Result::SERVICE_DISABLED;

    if (Spine::Reactor::isShuttingDown())
      return QueryServer::Result::SERVICE_DISABLED;

    // Apply the configured default contouring parallelism unless the caller set its own.
    if (mContourThreads > 1 && query.mAttributeList.getAttributeValue("contour.threads") == nullptr)
      query.mAttributeList.addAttribute("contour.threads", Fmi::to_string(mContourThreads));

    return mQueryServer->executeQuery(0, query);
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Execute query. */

Query_sptr Engine::executeQuery(Query_sptr query) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return query;

    if (Spine::Reactor::isShuttingDown())
      return query;

    // Apply the configured default contouring parallelism unless the caller set its own.
    if (mContourThreads > 1 && query->mAttributeList.getAttributeValue("contour.threads") == nullptr)
      query->mAttributeList.addAttribute("contour.threads", Fmi::to_string(mContourThreads));

    int result = mQueryServer->executeQuery(0, *query);
    if (result != 0)
    {
      Fmi::Exception exception(BCP, "The query server returns an error message!");
      exception.addParameter("Result", Fmi::to_string(result));
      exception.addParameter("Message", QueryServer::getResultString(result));

      switch (result)
      {
        case QueryServer::Result::NO_PRODUCERS_FOUND:
        {
          // Name what was searched for: the producer is often given only in the parameter
          // (for example T-K:MEPS), and the content server may simply not have it.
          std::string producers;
          for (const auto& name : query->mProducerNameList)
            producers += (producers.empty() ? "" : ",") + name;
          std::string parameters;
          for (const auto& param : query->mQueryParameterList)
            parameters += (parameters.empty() ? "" : ",") + param.mOrigParam;
          exception.addParameter("Producers", producers.empty() ? "-" : producers);
          exception.addParameter("Parameters", parameters.empty() ? "-" : parameters);
        }
          exception.addDetail("The reason for this situation is usually that the given producer is unknown");
          exception.addDetail("to the content server (check /grid-admin?method=getProducerInfoList)");
          exception.addDetail("or there are no producer list available in the grid engine's configuration "
              "file.");
          break;
        default:
          break;
      }
      throw exception;
    }
    return query;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get configuration file name. */

std::string Engine::getConfigurationFileName()
{
  FUNCTION_TRACE
  try
  {
    return mConfigurationFile_name;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get producer file name. */

std::string Engine::getProducerFileName()
{
  FUNCTION_TRACE
  try
  {
    return mProducerSearchList_filename;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get content server sptr. */

ContentServer_sptr Engine::getContentServer_sptr() const
{
  FUNCTION_TRACE
  try
  {
    if (mEnabled && mContentCacheEnabled)
      return mContentServerCache;
    if (!mContentServers.empty())
      return mContentServers[0];

    ContentServer_sptr sptr;
    return sptr;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get content source server sptr. */

ContentServer_sptr Engine::getContentSourceServer_sptr(uint idx) const
{
  FUNCTION_TRACE
  try
  {
    if (idx < mContentServers.size())
      return mContentServers[idx];

    ContentServer_sptr sptr;
    return sptr;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get data server sptr. */

DataServer_sptr Engine::getDataServer_sptr() const
{
  FUNCTION_TRACE
  try
  {
    return mDataServer;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get query server sptr. */

QueryServer_sptr Engine::getQueryServer_sptr() const
{
  FUNCTION_TRACE
  try
  {
    return mQueryServer;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Is grid producer. */

bool Engine::isGridProducer(const std::string& producer) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return false;

    std::string prod = producer;
    std::string tmp;
    if ((mProducerMappingDefinitions.getAlias(producer, tmp) && strchr(tmp.c_str(), ';') == nullptr))
    {
      // Replacing producer alias name with the (newbase) mapping name.
      prod = tmp;
    }

    // Finding (Radon) producer names according to the (newbase) producer name from the mappings.

    std::vector < std::string > nameList;

    AutoReadLock lock(&mProducerInfoList_modificationLock);
    getProducerNameList(prod, nameList);

    // Checking that the search of the current (Radon) producers is allower (defined in the
    // producers search file).

    for (auto& it : nameList)
    {
      if (it.empty())
        return true;  // The (newbase) producer is mapped to an empty (Radon) producer (=> default
                      // producer)

      for (auto& itm : mProducerSearchList)
      {
        if (strcasecmp(it.c_str(), itm.c_str()) == 0)
          return true;
      }
    }
    return false;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get parameter string. */

std::string Engine::getParameterString(const std::string& producer, const std::string& parameter) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return parameter;

    ParameterDetails_vec parameters;
    getParameterDetails(producer, parameter, parameters);

    std::string prod;
    std::string geomId;
    std::string level;
    std::string levelId;
    std::string forecastType;
    std::string forecastNumber;

    size_t len = parameters.size();

    // When no producer mapping is found for the parameter the details have a single record with
    // the producer name "producer;parameter", in which the producer and the parameter are the
    // names their aliases (if any) refer to, not necessarily the names requested here.

    if (len > 0 && strchr(parameters[0].mProducerName.c_str(), ';') == nullptr)
    {
      for (size_t t = 0; t < 1; t++)
      {
        if (parameters[t].mLevelId > "")
          levelId = parameters[t].mLevelId;

        if (parameters[t].mLevel > "")
          level = parameters[t].mLevel;

        if (parameters[t].mForecastType > "")
          forecastType = parameters[t].mForecastType;

        if (parameters[t].mForecastNumber > "")
          forecastNumber = parameters[t].mForecastNumber;

        if (parameters[t].mProducerName > "")
          prod = parameters[t].mProducerName;

        if (parameters[t].mGeometryId > "")
        {
          prod = parameters[t].mProducerName;
          geomId = parameters[t].mGeometryId;
        }
      }
      std::string paramStr = parameter + ":" + prod + ":" + geomId + ":" + levelId + ":" + level + ":" + forecastType + ":" + forecastNumber;
      return paramStr;
    }

    return parameter;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get producer name. */

std::string Engine::getProducerName(const std::string& aliasName) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return aliasName;

    // This method returns the producer's mapping name.

    mProducerMappingDefinitions.checkUpdates(false);

    // Finding the mapping name for the (newbase) producer alias. The producer name mappings look
    // like this:
    //   pal:pal_skandinavia
    //   pal_scandinavia:pal_skandinavia

    std::string prod = aliasName;
    if ((mProducerMappingDefinitions.getAlias(aliasName, prod) && strchr(prod.c_str(), ';') == nullptr))
      return prod;

    return aliasName;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get producer name list. */

void Engine::getProducerNameList(const std::string& mappingName, std::vector<std::string>& nameList) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return;

    // This method returns the list of (Radon) producers according to the (newbase) mapping name.

    mProducerMappingDefinitions.checkUpdates(false);

    std::vector < std::string > mappingList;
    mProducerMappingDefinitions.getAliasList(mappingName, mappingList);

    // The producer name mapping list looks like this:
    //   pal_skandinavia:SMARTMET;1096;;;
    //   pal_skandinavia:SMARTMETMTA;1096;;;

    for (auto& it : mappingList)
    {
      std::vector < std::string > partList;
      splitString(it, ';', partList);

      nameList.emplace_back(partList[0]);
    }

    if (nameList.empty())
      nameList.emplace_back(mappingName);
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get producer hash. */

UInt64 Engine::getProducerHash(T::ProducerId producerId) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return 0;

    // This method returns the hash of the producer's content information in the Content
    // Server. This is the fastest way to check if the cached content information is still
    // valid. The hash is updated if it is older than 120 seconds.

    ContentServer_sptr contentServer = getContentServer_sptr();
    time_t currentTime = time(nullptr);
    UInt64 hash = 0;

    {
      AutoReadLock lock(&mProducerHashMap_modificationLock);
      auto rec = mProducerHashMap.find(producerId);
      if (rec != mProducerHashMap.end() && (currentTime - rec->second.checkTime) <= 120)
        return rec->second.hash;
    }

    int result = contentServer->getHashByProducerId(0, producerId, hash);

    AutoWriteLock lock(&mProducerHashMap_modificationLock);
    if (result == 0)
    {
      HashRec hrec{};
      hrec.checkTime = currentTime;
      hrec.hash = hash;

      mProducerHashMap[producerId] = hrec;
      return hash;
    }

    auto rec = mProducerHashMap.find(producerId);
    if (rec != mProducerHashMap.end())
    {
      rec->second.checkTime = currentTime;
      rec->second.hash = 0;
    }

    return 0;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}



/*! \brief Engine: Get producer hash. */

UInt64 Engine::getProducerHash(const std::string& producerName) const
{
  try
  {
    UInt64 hash = 0;
    std::vector<std::string> nameList;
    getProducerNameList(producerName,nameList);
    if (!nameList.empty())
    {
      for (auto& it : nameList)
      {
        T::ProducerInfo producerInfo;
        getProducerInfoByName(it,producerInfo);
        if (producerInfo.mProducerId != 0)
        {
          hash += getProducerHash(producerInfo.mProducerId);
        }
      }
    }
    else
    {
      T::ProducerInfo producerInfo;
      getProducerInfoByName(producerName,producerInfo);
      if (producerInfo.mProducerId != 0)
      {
        hash += getProducerHash(producerInfo.mProducerId);
      }
    }

    return hash;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}



/*! \brief Engine: Get parameter details. */

void Engine::getParameterDetails(const std::string& aliasName, ParameterDetails_vec& parameterDetails) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return;

    mProducerMappingDefinitions.checkUpdates(false);

    std::vector <std::string> aliasStrings;
    mProducerMappingDefinitions.getAliasList(aliasName, aliasStrings);

    for (auto& aliasString : aliasStrings)
    {
      std::vector < std::string > partList;
      splitString(aliasString, ';', partList);

      ParameterDetails p;
      p.mOriginalProducer = aliasName;

      uint len = partList.size();
      for (uint t = 0; t < len; t++)
      {
        switch (t)
        {
          case 0:
            p.mProducerName = partList[t];
            break;

          case 1:
            p.mGeometryId = partList[t];
            break;

          case 2:
            p.mLevelId = partList[t];
            break;

          case 3:
            p.mLevel = partList[t];
            break;

          case 4:
            p.mForecastType = partList[t];
            break;

          case 5:
            p.mForecastNumber = partList[t];
            break;
          default:
            break;
        }
      }

      parameterDetails.emplace_back(p);
    }

    if (parameterDetails.empty())
    {
      ParameterDetails p;
      p.mOriginalProducer = aliasName;
      p.mProducerName = aliasName;
      parameterDetails.emplace_back(p);
    }
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get parameter alias. */

void Engine::getParameterAlias(const std::string& aliasName, std::string& aliasValue) const
{
  try
  {
    mParameterAliasDefinitions.getAlias(aliasName, aliasValue);
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}


/*! \brief Engine: Get parameter details. */

void Engine::getParameterDetails(const std::string& producerName, const std::string& parameterName, ParameterDetails_vec& parameterDetails) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return;

    mProducerMappingDefinitions.checkUpdates(false);
    mParameterAliasDefinitions.checkUpdates(false);


    //std::cout << "DETAILS [" << producerName << "] [" << parameterName << "]\n";
    std::string prod = producerName;
    std::string tmp;

    // Finding the mapping name for the (newbase) producer. The producer name mappings look like
    // this:
    //
    //   pal:pal_skandinavia
    //
    // The name found may be an alias too. An alias which refers to itself, directly or through
    // other aliases, ends the search.

    std::set<std::string> aliases;
    aliases.insert(toLowerString(prod));
    while (mProducerMappingDefinitions.getAlias(prod, tmp) && strchr(tmp.c_str(), ';') == nullptr)
    {
      if (!aliases.insert(toLowerString(tmp)).second)
        break;
      prod = tmp;
    }

    // Finding "official name" for the parameter alias name. This name is used in the parameter
    // mapping files when the query is executed. The parameter alias definitions look like this:
    //
    //   fog:FogIntensity
    //   rtype:PrecipitationType

    std::string fullParam = parameterName;
    mParameterAliasDefinitions.getAlias(parameterName, fullParam);

    // Finding producer mapping for the parameter. The point is that different (newbase) parameters
    // might be mapped to different (Radon) producers.The mapping list looks like this:
    //
    //   pal_skandinavia;FogIntensity:SMARTMET;1096;;;;;
    //   pal_skandinavia;PrecipitationType:SMARTMETMTA;1096;;;;;
    //
    // Notice that this search only maps the (newbase) producer and the parameter information into
    // the producer name, geometry, levelId, level, forecast type and forecast number used by the
    // Radon. This means that the current (newbase) parameter name should be found from the
    // parameter mapping files (this is not checked here). For example:
    //
    //   SMARTMET;FogIntensity;2;FOGINT-N;1096;1;6;00000;2;2;2;0;E;;;;
    //   SMARTMETMTA;PrecipitationType;2;PRECTYPE-N;1096;1;6;00000;2;2;2;0;E;;;;


    std::vector<std::string> list;
    splitString(fullParam,':',list);

    std::string param;
    uint plen = list.size();
    if (plen > 1)
      param = list[0];
    else
      param = fullParam;

    //std::cout << "PARAM [" << fullParam << "] [" << param << "] [" << parameterName << "]\n";

    std::string key = prod + ";" + param;
    std::vector < std::string > mappingList;
    mProducerMappingDefinitions.getAliasList(key, mappingList);

    for (auto& it : mappingList)
    {
      std::vector <std::string> partList;
      splitString(it, ';', partList);

      ParameterDetails p;
      p.mOriginalProducer = prod;
      p.mOriginalParameter = parameterName;

      uint len = partList.size();

      for (uint t = 0; t < len; t++)
      {
        std::string val = partList[t];
        if (plen > (t+1)  &&  !list[t+1].empty())
          val = list[t+1];

        switch (t)
        {
          case 0:
            p.mProducerName = val;
            break;

          case 1:
            p.mGeometryId = val;
            break;

          case 2:
            p.mLevelId = val;
            break;

          case 3:
            p.mLevel = val;
            break;

          case 4:
            p.mForecastType = val;
            break;

          case 5:
            p.mForecastNumber = val;
            break;
          default:
            break;
        }
      }

      //p.print(std::cout,0,0);
      parameterDetails.emplace_back(p);
    }

    if (parameterDetails.empty())
    {
      ParameterDetails p;
      p.mOriginalProducer = prod;
      p.mOriginalParameter = fullParam;
      p.mProducerName = prod + ";" + fullParam;
      //p.print(std::cout,0,0);
      parameterDetails.emplace_back(p);
    }
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}



/*! \brief Engine: Get parameter details. */

void Engine::getParameterDetails(const std::string& producerName, const std::string& parameterName, const std::string& level, ParameterDetails_vec& parameterDetails) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return;

    getParameterDetails(producerName, parameterName, parameterDetails);
    for (auto& parameterDetail : parameterDetails)
      parameterDetail.mLevel = level;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get parameter mappings. */

void Engine::getParameterMappings(
    const std::string& producerName,
    const std::string& parameterName,
    T::GeometryId geometryId,
    bool onlySearchEnabled,
    QueryServer::ParameterMapping_vec& mappings) const
{
  try
  {
    if (!mEnabled)
      return;

    if (!mParameterMappingDefinitions)
      return;

    AutoReadLock lock(&mParameterMappingDefinitions_modificationLock);

    for (auto& m : *mParameterMappingDefinitions)
    {
      m.getMappings(producerName, parameterName, geometryId, onlySearchEnabled, mappings);
    }

    for (auto& mParameterAliasMapping : mParameterAliasMappings)
    {
      mParameterAliasMapping.getMappings(producerName, parameterName, geometryId, onlySearchEnabled, mappings);
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

/*! \brief Engine: Get parameter mappings. */

void Engine::getParameterMappings(const std::string& producerName, const std::string& parameterName, bool onlySearchEnabled, QueryServer::ParameterMapping_vec& mappings) const
{
  try
  {
    if (!mEnabled)
      return;

    if (!mParameterMappingDefinitions)
      return;

    AutoReadLock lock(&mParameterMappingDefinitions_modificationLock);

    for (auto& m : *mParameterMappingDefinitions)
    {
      m.getMappings(producerName, parameterName, onlySearchEnabled, mappings);
    }

    for (auto& mParameterAliasMapping : mParameterAliasMappings)
    {
      mParameterAliasMapping.getMappings(producerName, parameterName, onlySearchEnabled, mappings);
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

/*! \brief Engine: Get parameter mappings. */

void Engine::getParameterMappings(
    const std::string& producerName,
    const std::string& parameterName,
    T::GeometryId geometryId,
    T::ParamLevelId levelId,
    T::ParamLevel level,
    bool onlySearchEnabled,
    QueryServer::ParameterMapping_vec& mappings) const
{
  try
  {
    if (!mEnabled)
      return;

    if (!mParameterMappingDefinitions)
      return;

    AutoReadLock lock(&mParameterMappingDefinitions_modificationLock);

    for (auto& m : *mParameterMappingDefinitions)
    {
      m.getMappings(producerName, parameterName, geometryId, levelId, level, onlySearchEnabled, mappings);
    }

    for (auto& mParameterAliasMapping : mParameterAliasMappings)
    {
      mParameterAliasMapping.getMappings(producerName, parameterName, geometryId, levelId, level, onlySearchEnabled, mappings);
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

/*! \brief Engine: Get parameter mappings. */

void Engine::getParameterMappings(
    const std::string& producerName,
    const std::string& parameterName,
    T::ParamLevelId levelId,
    T::ParamLevel level,
    bool onlySearchEnabled,
    QueryServer::ParameterMapping_vec& mappings) const
{
  try
  {
    if (!mEnabled)
      return;

    if (!mParameterMappingDefinitions)
      return;

    AutoReadLock lock(&mParameterMappingDefinitions_modificationLock);

    for (auto& m : *mParameterMappingDefinitions)
    {
      m.getMappings(producerName, parameterName, levelId, level, onlySearchEnabled, mappings);
    }

    for (auto& mParameterAliasMapping : mParameterAliasMappings)
    {
      mParameterAliasMapping.getMappings(producerName, parameterName, levelId, level, onlySearchEnabled, mappings);
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

/*! \brief Engine: Map parameter details. */

/*! \brief Engine: Get the parameter mappings of a parameter detail. */

void Engine::getParameterDetailMappings(const ParameterDetails& parameterDetail,QueryServer::ParameterMapping_vec& mappings) const
{
  try
  {
    if (parameterDetail.mLevelId > " " || parameterDetail.mLevel > " ")
    {
      getParameterMappings(parameterDetail.mProducerName, parameterDetail.mOriginalParameter, toInt32(parameterDetail.mGeometryId.c_str()), toInt32(parameterDetail.mLevelId.c_str()),
          toInt32(parameterDetail.mLevel.c_str()), false, mappings);
      if (mappings.empty() && parameterDetail.mLevel < " ")
      {
        getParameterMappings(parameterDetail.mProducerName, parameterDetail.mOriginalParameter, toInt32(parameterDetail.mGeometryId.c_str()), toInt32(parameterDetail.mLevelId.c_str()), -1, false,
            mappings);
      }
    }
    else
    {
      getParameterMappings(parameterDetail.mProducerName, parameterDetail.mOriginalParameter, toInt32(parameterDetail.mGeometryId.c_str()), true, mappings);
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Add the analysis and forecast times of the contents to the mapping details. */

void Engine::addMappingTimes(MappingDetails& details,T::ContentInfoList& contentInfoList) const
{
  try
  {
    uint len = contentInfoList.getLength();
    AutoReadLock lock(&mProducerInfoList_modificationLock);
    for (uint t = 0; t < len; t++)
    {
      T::ContentInfo* cInfo = contentInfoList.getContentInfoByIndex(t);
      if (cInfo != nullptr)
      {
        T::GenerationInfo* gInfo = mGenerationInfoList.getGenerationInfoById(cInfo->mGenerationId);
        if (gInfo != nullptr)
        {
          auto tt = details.mTimes.find(gInfo->mAnalysisTime);
          if (tt != details.mTimes.end())
          {
            tt->second.insert(cInfo->getForecastTime());
          }
          else
          {
            std::set < std::string > ttt;
            ttt.insert(cInfo->getForecastTime());
            details.mTimes.insert(std::pair<std::string, std::set<std::string>>(gInfo->mAnalysisTime, ttt));
          }
        }
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



void Engine::mapParameterDetails(ParameterDetails_vec& parameterDetails) const
{
  try
  {
    if (!mEnabled)
      return;

    ContentServer_sptr contentServer = getContentServer_sptr();

    for (auto& parameterDetail : parameterDetails)
    {
      QueryServer::ParameterMapping_vec mappings;
      getParameterDetailMappings(parameterDetail, mappings);

      for (auto& mapping : mappings)
      {
        MappingDetails details;
        details.mMapping = mapping;

        T::ContentInfoList contentInfoList;
        int result = contentServer->getContentListByParameterAndProducerName(0, mapping.mProducerName, mapping.mParameterKeyType, mapping.mParameterKey,
            mapping.mParameterLevelId, mapping.mParameterLevel, mapping.mParameterLevel, -1, -1, mapping.mGeometryId, std::string("19000101T000000"), std::string("21000101T000000"), 0,
            contentInfoList);
        if (result == 0)
          addMappingTimes(details, contentInfoList);

        parameterDetail.mMappings.emplace_back(details);
      }
    }
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get producer alias. */

std::string Engine::getProducerAlias(const std::string& producerName, int levelId) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return producerName;

    // This method returns the producer mapping name. Sometimes the same alias name
    // is used for different mappings. In this case the requested level type might
    // help us to identify the correct producer.

    // The mapping definitions might look like this (aliasName + levelId):
    //   ec:ecmwf_maailma_pinta
    //   ec;2:ecmwf_maailma_painepinta

    mProducerMappingDefinitions.checkUpdates(false);

    std::string prod = producerName;
    std::string tmp = producerName;
    if (levelId >= 0)
      tmp = producerName + ";" + std::to_string(levelId);

    if (mProducerMappingDefinitions.getAlias(tmp, prod) && strchr(prod.c_str(), ';') == nullptr)
      return prod;

    return producerName;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get producer info. */

ContentTable Engine::getProducerInfo(std::optional<std::string> producer,const std::string& timeFormat) const
{
  try
  {
    updateProducerAndGenerationList();

    std::unique_ptr<Fmi::TimeFormatter> timeFormatter(Fmi::TimeFormatter::create(timeFormat));
    std::unique_ptr< Spine::Table > resultTable(new Spine::Table);

    Spine::TableFormatter::Names headers
    { "#", "ProducerName", "ProducerId", "Title", "Description", "NumOfGenerations", "NewestGeneration", "OldestGeneration" };
    resultTable->setNames(headers);
    resultTable->setTitle("SmartMet Admin");

    AutoReadLock lock(&mProducerInfoList_modificationLock);

    uint len = mProducerInfoList.getLength();
    uint row = 0;
    for (uint t = 0; t < len; t++)
    {
      T::ProducerInfo* info = mProducerInfoList.getProducerInfoByIndex(t);

      if (!producer || strcasecmp(producer->c_str(), info->mName.c_str()) == 0)
      {
        T::GenerationInfoList generationList;
        mGenerationInfoList.getGenerationInfoListByProducerId(info->mProducerId, generationList);

        uint glen = generationList.getLength();
        if (glen > 0)
        {
          generationList.sort(T::GenerationInfo::ComparisonMethod::analysisTime);

          // Row number
          resultTable->set(0, row, Fmi::to_string(row + 1));

          // Producer name
          resultTable->set(1, row, info->mName);

          // Producer id
          resultTable->set(2, row, Fmi::to_string(info->mProducerId));

          // Producer title
          resultTable->set(3, row, info->mTitle);

          // Producer description
          resultTable->set(4, row, info->mDescription);

          // Number of generations
          resultTable->set(5, row, Fmi::to_string(glen));

          T::GenerationInfo* newest = generationList.getGenerationInfoByIndex(glen - 1);
          T::GenerationInfo* oldest = generationList.getGenerationInfoByIndex(0);

          // Newest generation

          if (!timeFormat.empty()  &&  strcasecmp(timeFormat.c_str(),"ISO") != 0)
          {
            // Analysis time
            Fmi::DateTime fTime = toTimeStamp(newest->mAnalysisTime);
            resultTable->set(6, row, timeFormatter->format(fTime));

            // Oldest generation
            Fmi::DateTime lTime = toTimeStamp(oldest->mAnalysisTime);
            resultTable->set(7, row, timeFormatter->format(lTime));
          }
          else
          {
            resultTable->set(6, row, newest->mAnalysisTime);

            // Oldest generation
            resultTable->set(7, row, oldest->mAnalysisTime);
          }

          row++;
        }
      }
    }

    return resultTable;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}



/*! \brief Engine: Get the FMI parameter names (output1) and their alias names (output2) of the generation geometry. */

void Engine::getGeometryParameterNames(const T::ProducerInfo& info,const std::set<std::string>& paramKeyList,std::ostringstream& output1,std::ostringstream& output2) const
{
  try
  {
    if (!mParameterMappingDefinitions)
      return;

    AutoReadLock lock(&mParameterMappingDefinitions_modificationLock);


    std::set<std::string> paramList;
    for (auto pk = paramKeyList.begin(); pk != paramKeyList.end(); ++pk)
    {
      QueryServer::ParameterMapping_vec mappings;
      for (auto& mf : *mParameterMappingDefinitions)
      {
        mf.getMappingsByParamKey(info.mName,T::ParamKeyTypeValue::FMI_NAME,*pk,-1,-1,-1,mappings);
      }

      for (auto& mapping : mappings)
      {
        if (strcasecmp(pk->c_str(),mapping.mParameterName.c_str()) != 0)
          paramList.insert(mapping.mParameterName);
      }

      if (pk != paramKeyList.begin())
       output1 << ",";

      output1 << *pk;
    }

    output2 << joinStrings(paramList);
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Add the generation info rows of the ready geometries of the generation (the caller holds the producer info lock). */

void Engine::addGenerationInfoRows(Spine::Table& resultTable,uint& row,const T::ProducerInfo& info,const T::GenerationInfo& gInfo,
    ContentServer::ServiceInterface& contentServer,const std::string& timeFormat,const Fmi::TimeFormatter* timeFormatter) const
{
  try
  {
    T::GeometryInfoList geometryInfoList;
    // If there are no geometry status information available, it is generated.
    bool cacheable = getGenerationGeometries(gInfo,contentServer,geometryInfoList);

    const std::set<T::ParamLevelId> noLevelIds;
    uint geomLen = geometryInfoList.getLength();
    for (uint gg = 0; gg < geomLen; gg++)
    {
      T::GeometryInfo *geom = geometryInfoList.getGeometryInfoByIndex(gg);
      if (geom == nullptr ||  geom->mStatus != T::GeometryInfo::Status::Ready)
        continue;

      GeometryContent_sptr content = getGeometryContent(gInfo,*geom,cacheable,noLevelIds,true,contentServer);
      const std::set<std::string>& contentTimeList = content->times;

      std::ostringstream output1;
      std::ostringstream output2;

      getGeometryParameterNames(info,content->paramKeys,output1,output2);

      uint slen = contentTimeList.size();
      if (slen > 0)
      {
        auto first = contentTimeList.begin();
        auto last = contentTimeList.rbegin();

        // Producer name
        resultTable.set(0, row, info.mName);

        // Geometry id
        resultTable.set(1, row, std::to_string(geom->mGeometryId));

        // Timesteps
        resultTable.set(2, row, std::to_string(slen));

        setGenerationTimes(resultTable,row,gInfo.mAnalysisTime,*first,*last,geom->mModificationTime,timeFormat,timeFormatter);

        // FMI Parameters
        resultTable.set(7, row, output1.str());

        // Parameter alias names
        resultTable.set(8, row, output2.str());

        row++;
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Count the ready geometries of the generations of a producer status record item ("producer[:geometryId]") by analysis time and geometry. Returns false if the producer is not found. */

bool Engine::countGenerationGeometries(const std::string& recordItem,time_t currentTime,ContentServer::ServiceInterface& contentServer,
    T::GeometryInfoList& tmpGeometryInfoList,std::map<std::string,std::vector<std::pair<uint,int>>>& counterList) const
{
  try
  {
    AutoReadLock lock(&mProducerInfoList_modificationLock);

    std::vector <std::string> list;
    splitString(recordItem, ':',list);

    // An empty item is not a producer
    if (list.empty())
      return false;

    std::string producerName = list[0];
    int geometryId = 0;
    if (list.size() > 1)
      geometryId = toInt32(list[1]);

    T::ProducerInfo *pInfo = mProducerInfoList.getProducerInfoByName(producerName);
    if (!pInfo)
    {
      //printf("PRODUCER [%s] NOT FOUND\n",(*rec)[t].c_str());
      return false;
    }

    //printf("PRODUCER %s\n",pInfo->mName.c_str());
    T::GenerationInfoList generationInfoList;
    mGenerationInfoList.getGenerationInfoListByProducerId(pInfo->mProducerId,generationInfoList);
    //printf("GENERATIONS %u/%u\n",generationInfoList.getLength(),mGenerationInfoList.getLength());

    uint len = generationInfoList.getLength();
    for (uint g = 0; g < len; g++)
    {
      T::GenerationInfo *gInfo = generationInfoList.getGenerationInfoByIndex(g);
      time_t deletionTime = gInfo->mDeletionTime;

      if (deletionTime == 0 || (currentTime + 120) < deletionTime)
      {
        T::GeometryInfoList geometryInfoList;
        getExtGenerationGeometries(*gInfo,contentServer,tmpGeometryInfoList,geometryInfoList);

        uint geomLen = geometryInfoList.getLength();
        for (uint gg = 0; gg < geomLen; gg++)
        {
          T::GeometryInfo *geom = geometryInfoList.getGeometryInfoByIndex(gg);
          if (geom != nullptr &&  geom->mStatus == T::GeometryInfo::Status::Ready  &&  (geometryId == geom->mGeometryId  ||  geometryId == 0))
          {
            std::string key = gInfo->mAnalysisTime + ":" + std::to_string(geom->mGeometryId);
            auto p = counterList.find(key);
            if (p != counterList.end())
              p->second.emplace_back(std::pair<T::GenerationId,int>(geom->mGenerationId,geom->mGeometryId));
            else
            {
              std::vector<std::pair<uint,int>> cntList;
              cntList.emplace_back(std::pair<T::GenerationId,int>(geom->mGenerationId,geom->mGeometryId));
              counterList.insert(std::pair<std::string,std::vector<std::pair<uint,int>>>(key,cntList));
            }
          }
        }
      }
    }
    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Get the geometries of the generation. If there are no geometry status information available,
    it is generated to tmpGeometryInfoList. */

void Engine::getExtGenerationGeometries(const T::GenerationInfo& gInfo,ContentServer::ServiceInterface& contentServer,
    T::GeometryInfoList& tmpGeometryInfoList,T::GeometryInfoList& geometryInfoList) const
{
  try
  {
    mGeometryInfoList.getGeometryInfoListByGenerationId(gInfo.mGenerationId,geometryInfoList);

    uint geomLen = geometryInfoList.getLength();
    if (geomLen != 0)
      return;

    // It seems that there are no geometry status information available. Let's generate it.

    std::set<T::GeometryId> geometryIdList;
    contentServer.getContentGeometryIdListByGenerationId(0,gInfo.mGenerationId,geometryIdList);
    if (!geometryIdList.empty())
    {
      for (int gi : geometryIdList)
      {
        auto *geom = new T::GeometryInfo();
        geom->mProducerId = gInfo.mProducerId;
        geom->mGenerationId = gInfo.mGenerationId;
        geom->mGeometryId = gi;
        geom->mModificationTime = gInfo.mModificationTime;
        geom->mDeletionTime = gInfo.mDeletionTime;
        geom->mStatus = gInfo.mStatus;
        tmpGeometryInfoList.addGeometryInfo(geom);
      }
    }

    tmpGeometryInfoList.getGeometryInfoListByGenerationId(gInfo.mGenerationId,geometryInfoList);
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Add the FMI parameter names of the geometry (paramList1) which have aliases (paramList2). */

void Engine::addAliasedParameterNames(const std::string& producerAlias,const T::ProducerInfo& pInfo,const T::GeometryInfo& geom,
    ContentServer::ServiceInterface& contentServer,std::set<std::string>& paramList1,std::set<std::string>& paramList2) const
{
  try
  {
    AutoReadLock lock(&mParameterMappingDefinitions_modificationLock);
    std::set<std::string> paramKeyList;
    contentServer.getContentParamKeyListByGenerationAndGeometryId(0,geom.mGenerationId,geom.mGeometryId,T::ParamKeyTypeValue::FMI_NAME,paramKeyList);

    for (const auto& pk : paramKeyList)
    {
      QueryServer::ParameterMapping_vec mappings;
      for (auto& mf : *mParameterMappingDefinitions)
      {
        mf.getMappingsByParamKey(pInfo.mName,T::ParamKeyTypeValue::FMI_NAME,pk,-1,-1,-1,mappings);
      }

      for (auto& mapping : mappings)
      {
        if (strcasecmp(pk.c_str(),mapping.mParameterName.c_str()) != 0)
        {
          std::string name = producerAlias + ";" + mapping.mParameterName;
          std::string alias;
          if (mProducerMappingDefinitions.getAlias(name,alias))
          {
            paramList1.insert(pk);
            paramList2.insert(mapping.mParameterName);
          }
        }
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Get the latest modification time and the FMI parameter names (paramList1) having aliases (paramList2) of the geometries. */

void Engine::getExtParameterNames(const std::string& producerAlias,const std::vector<std::pair<uint,int>>& geometries,T::GeometryInfoList& tmpGeometryInfoList,
    ContentServer::ServiceInterface& contentServer,time_t& modTime,std::set<std::string>& paramList1,std::set<std::string>& paramList2) const
{
  try
  {
    for (auto g = geometries.begin(); g != geometries.end(); ++g)
    {
      //printf(" --- %u %d\n",g->first,g->second);
      //T::GenerationInfo *gInfo = mGenerationInfoList.getGenerationInfoById(g->first);
      T::GeometryInfo *geom = mGeometryInfoList.getGeometryInfoById(g->first,g->second,0);
      if (!geom)
        geom = tmpGeometryInfoList.getGeometryInfoById(g->first,g->second,0);

      if (geom && geom->mModificationTime > modTime)
      {
        modTime = geom->mModificationTime;
      }

      if (!geom ||  !mParameterMappingDefinitions)
        continue;

      T::ProducerInfo *pInfo = mProducerInfoList.getProducerInfoById(geom->mProducerId);
      if (pInfo)
        addAliasedParameterNames(producerAlias,*pInfo,*geom,contentServer,paramList1,paramList2);
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Add the ext generation info row of an analysis time and geometry ("analysisTime:geometryId") of a producer status record. */

void Engine::addExtGenerationInfoRow(Spine::Table& resultTable,uint& row,const std::string& producerAlias,const std::string& key,
    const std::vector<std::pair<uint,int>>& geometries,T::GeometryInfoList& tmpGeometryInfoList,ContentServer::ServiceInterface& contentServer,
    const std::string& timeFormat,const Fmi::TimeFormatter* timeFormatter) const
{
  try
  {
    time_t modTime = 0;

    std::set<std::string> contentTimeList;
    //printf("CONTENT [%s] [%u][%d]\n",it->first.c_str(),it->second[0].first,it->second[0].second);
    contentServer.getContentTimeListByGenerationAndGeometryId(0,geometries[0].first,geometries[0].second,contentTimeList);

    uint slen = contentTimeList.size();
    if (slen == 0)
      return;

    std::set<std::string> paramList1;
    std::set<std::string> paramList2;
    getExtParameterNames(producerAlias,geometries,tmpGeometryInfoList,contentServer,modTime,paramList1,paramList2);

    auto first = contentTimeList.begin();
    auto last = contentTimeList.rbegin();
    std::vector<std::string> ss;
    splitString(key,':',ss);

    // Producer name
    resultTable.set(0, row, producerAlias);

    // Geometry id
    resultTable.set(1, row, ss[1]);

    // Timesteps
    resultTable.set(2, row, std::to_string(slen));

    setGenerationTimes(resultTable,row,ss[0],*first,*last,modTime,timeFormat,timeFormatter);

    // FMI Parameters
    resultTable.set(7, row, joinStrings(paramList1));

    // Parameter alias names
    resultTable.set(8, row, joinStrings(paramList2));

    row++;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Get generation info. */

ContentTable Engine::getGenerationInfo(std::optional<std::string> producer,std::string timeFormat) const
{
  try
  {
    updateProducerAndGenerationList();

    /*
     * Almost same information can be fetched with getEngineMetadata() method.
     * Maybe this could be used also here.

    if (producer)
    {
      auto list = getEngineMetadata(producer->c_str());
      for (auto it=list.begin(); it != list.end();++it)
        it->print(std::cout,0,0);
    }
    else
    {
      auto list = getEngineMetadata("");
      for (auto it=list.begin(); it != list.end();++it)
        it->print(std::cout,0,0);
    }
    */

    if (timeFormat.empty())
      timeFormat = "iso";

    std::unique_ptr<Fmi::TimeFormatter> timeFormatter(Fmi::TimeFormatter::create(timeFormat));

    std::unique_ptr<Spine::Table> resultTable(new Spine::Table);

    Spine::TableFormatter::Names headers
    {"ProducerName", "GeometryId", "Timesteps", "AnalysisTime", "MinTime", "MaxTime", "ModificationTime", "FmiParameters", "ParameterAliases" };
    resultTable->setNames(headers);
    resultTable->setTitle("SmartMet Admin");

    ContentServer_sptr contentServer = getContentServer_sptr();
    time_t currentTime = time(nullptr);
    AutoReadLock lock(&mProducerInfoList_modificationLock);

    uint len = mProducerInfoList.getLength();
    uint row = 0;
    for (uint t = 0; t < len; t++)
    {
      T::ProducerInfo* info = mProducerInfoList.getProducerInfoByIndex(t);

      if (!producer || strcasecmp(producer->c_str(), info->mName.c_str()) == 0)
      {
        T::GenerationInfoList generationList;
        mGenerationInfoList.getGenerationInfoListByProducerId(info->mProducerId, generationList);

        uint glen = generationList.getLength();
        if (glen > 0)
        {
          generationList.sort(T::GenerationInfo::ComparisonMethod::analysisTime);

          glen = generationList.getLength();
          for (uint g=0; g<glen; g++)
          {
            T::GenerationInfo *gInfo = generationList.getGenerationInfoByIndex(g);
            time_t deletionTime = gInfo->mDeletionTime;
            if (deletionTime == 0 || (currentTime + 120) < deletionTime)
              addGenerationInfoRows(*resultTable,row,*info,*gInfo,*contentServer,timeFormat,timeFormatter.get());
          }
        }
      }
    }

    return resultTable;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}



/*! \brief Engine: Get ext generation info. */

ContentTable Engine::getExtGenerationInfo(std::optional<std::string> producer,std::string timeFormat) const
{
  try
  {
    updateProducerAndGenerationList();

    if (timeFormat.empty())
      timeFormat = "iso";

    T::GeometryInfoList tmpGeometryInfoList;

    std::unique_ptr<Fmi::TimeFormatter> timeFormatter(Fmi::TimeFormatter::create(timeFormat));
    std::unique_ptr<Spine::Table> resultTable(new Spine::Table);
    Spine::TableFormatter::Names headers
    { "ProducerName", "GeometryId", "Timesteps", "AnalysisTime", "MinTime", "MaxTime", "ModificationTime", "FmiParameters", "ParameterAliases" };
    resultTable->setNames(headers);
    resultTable->setTitle("SmartMet Admin");

    if (mProducerStatusFile.empty())
      return resultTable;

    ContentServer_sptr contentServer = getContentServer_sptr();

    std::vector<std::vector<std::string>> records;
    readCsvFile(mProducerStatusFile.c_str(),records);

    time_t currentTime = time(nullptr);
    uint row = 0;

    //printf("RECORDS %ld\n",records.size());
    for (auto& record : records)
    {
      uint sz = record.size();
      if (sz > 1 && (!producer ||  producer->empty() || strcasecmp(producer->c_str(),record[0].c_str()) == 0))
      {
        bool available = true;
        std::map<std::string,std::vector<std::pair<uint,int>>> counterList;

        for (uint t=1; t<sz && available; t++)
          available = countGenerationGeometries(record[t],currentTime,*contentServer,tmpGeometryInfoList,counterList);

        tmpGeometryInfoList.sort(T::GeometryInfo::ComparisonMethod::generationId);


        for (auto& it : counterList)
        {
          if (it.second.size() == (sz-1))
            addExtGenerationInfoRow(*resultTable,row,record[0],it.first,it.second,tmpGeometryInfoList,*contentServer,timeFormat,timeFormatter.get());
        }
      }
    }

    return resultTable;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}




/*! \brief Engine: Get parameter info. */

ContentTable Engine::getParameterInfo(std::optional<std::string> producer) const
{
  FUNCTION_TRACE
  try
  {
    Spine::TableFormatter::Names headers
    { "#", "Producer", "FmiParameterName", "FmiParameterId", "NewbaseParameterName", "NewbaseParameterId", "Unit", "Description" };
    std::unique_ptr<Spine::Table> resultTable(new Spine::Table);
    resultTable->setNames(headers);
    resultTable->setTitle("Grid parameters");

    AutoReadLock lock(&mParameterMappingDefinitions_modificationLock);

    if (!mParameterTable->empty())
    {
      auto startRow = mParameterTable->minj();
      auto endRow = mParameterTable->maxj();
      auto endCol = mParameterTable->maxi();

      uint row = 0;
      if (producer)
      {
        for (std::size_t y = startRow; y <= endRow; y++)
        {
          auto p = mParameterTable->get(1, y);
          if (strcasecmp(p.c_str(), producer->c_str()) == 0)
          {
            resultTable->set(0, row, std::to_string(row + 1));
            for (std::size_t x = 1; x <= endCol; x++)
            {
              resultTable->set(x, row, mParameterTable->get(x, y));
            }
            row++;
          }
        }
      }
      else
      {
        for (std::size_t y = startRow; y <= endRow; y++)
        {
          for (std::size_t x = 0; x <= endCol; x++)
          {
            resultTable->set(x, row, mParameterTable->get(x, y));
          }
          row++;
        }
      }
    }

    return resultTable;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}



/*! \brief Engine: Add the metadata of the generations of the producer (the caller holds the producer info lock). */

void Engine::addProducerMetaData(std::list<MetaData>& metaDataList,const T::ProducerInfo& pInfo,ContentServer::ServiceInterface& contentServer,time_t currentTime) const
{
  try
  {
    std::set<T::ParamLevelId> levelIdList;
    getProducerLevelIdList(pInfo.mProducerId,levelIdList);

    T::GenerationInfoList generationList;
    mGenerationInfoList.getGenerationInfoListByProducerId(pInfo.mProducerId, generationList);

    uint glen = generationList.getLength();
    if (glen == 0  || levelIdList.empty())
      return;

    generationList.sort(T::GenerationInfo::ComparisonMethod::analysisTime);

    glen = generationList.getLength();
    for (uint g=0; g<glen; g++)
    {
      T::GenerationInfo *gInfo = generationList.getGenerationInfoByIndex(g);
      time_t deletionTime = gInfo->mDeletionTime;

      if (deletionTime == 0 || (currentTime + 120) < deletionTime)
      {
        T::GeometryInfoList geometryInfoList;
        bool cacheable = getGenerationGeometries(*gInfo,contentServer,geometryInfoList);

        uint geomLen = geometryInfoList.getLength();
        for (uint gg = 0; gg < geomLen; gg++)
        {
          T::GeometryInfo *geom = geometryInfoList.getGeometryInfoByIndex(gg);
          if (geom != nullptr &&  geom->mStatus == T::GeometryInfo::Status::Ready)
          {
            GeometryContent_sptr content = getGeometryContent(*gInfo,*geom,cacheable,levelIdList,false,contentServer);
            addGeometryMetaData(metaDataList,pInfo,*gInfo,*geom,*content,levelIdList);
          }
        }
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Get the geometries of the generation (from the content if not known). Returns false if the geometries were made up from the content. */

bool Engine::getGenerationGeometries(const T::GenerationInfo& gInfo,ContentServer::ServiceInterface& contentServer,T::GeometryInfoList& geometryInfoList) const
{
  try
  {
    mGeometryInfoList.getGeometryInfoListByGenerationId(gInfo.mGenerationId,geometryInfoList);

    uint geomLen = geometryInfoList.getLength();
    if (geomLen > 0)
      return true;

    std::set<T::GeometryId> geometryIdList;
    contentServer.getContentGeometryIdListByGenerationId(0,gInfo.mGenerationId,geometryIdList);
    if (!geometryIdList.empty())
    {
      for (int gi : geometryIdList)
      {
        auto *geom = new T::GeometryInfo();
        geom->mProducerId = gInfo.mProducerId;
        geom->mGenerationId = gInfo.mGenerationId;
        geom->mGeometryId = gi;
        geom->mModificationTime = gInfo.mModificationTime;
        geom->mDeletionTime = gInfo.mDeletionTime;
        geom->mStatus = gInfo.mStatus;
        geometryInfoList.addGeometryInfo(geom);
      }
    }
    return false;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Add the metadata of each level type of the geometry. */

void Engine::addGeometryMetaData(std::list<MetaData>& metaDataList,const T::ProducerInfo& pInfo,const T::GenerationInfo& gInfo,const T::GeometryInfo& geom,const GeometryContent& content,const std::set<T::ParamLevelId>& levelIdList) const
{
  try
  {
    for (short levelId : levelIdList)
    {
      auto level = content.levels.find(levelId);
      if (level == content.levels.end() || level->second.times.empty())
        continue;

      MetaData metaData;
      metaData.times = level->second.times;
      metaData.levels = level->second.levels;

      metaData.producerId = pInfo.mProducerId;
      metaData.producerName = pInfo.mName;
      metaData.producerDescription = pInfo.mDescription;
      metaData.generationId = gInfo.mGenerationId;
      metaData.analysisTime = gInfo.mAnalysisTime;
      metaData.geometryId = geom.mGeometryId;

      setGeometryMetaData(metaData,geom.mGeometryId);

      metaData.levelId = levelId;

      Identification::LevelDef levelDef;
      if (Identification::gridDef.getFmiLevelDef(levelId,levelDef))
      {
        metaData.levelName = levelDef.mName;
        metaData.levelDescription = levelDef.mDescription;
      }

      setParameterMetaData(metaData,level->second.paramKeys);
      metaDataList.push_back(metaData);
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



namespace
{
/*! \brief Write the items added to and removed from a set, at most three of each by name. */

template <typename Item>
void describeSetChanges(std::ostringstream& out,const char* what,const std::set<Item>& oldItems,const std::set<Item>& newItems)
{
  std::vector<Item> added;
  std::vector<Item> removed;
  std::set_difference(newItems.begin(),newItems.end(),oldItems.begin(),oldItems.end(),std::back_inserter(added));
  std::set_difference(oldItems.begin(),oldItems.end(),newItems.begin(),newItems.end(),std::back_inserter(removed));
  if (added.empty() && removed.empty())
    return;

  auto list = [&out](const char* label,const std::vector<Item>& items)
  {
    if (items.empty())
      return;
    out << " " << label << " " << items.size() << " (";
    const std::size_t shown = std::min<std::size_t>(items.size(),3);
    for (std::size_t i = 0; i < shown; i++)
      out << (i > 0 ? ", " : "") << items[i];
    if (items.size() > shown)
      out << ", ...";
    out << ")";
  };

  if (out.tellp() > 0)
    out << ";";
  out << " " << what;
  list("added",added);
  list("removed",removed);
}
}  // namespace



/*! \brief GeometryContent: The differences from an earlier content, for the log. Only the parts read in both are compared. */

std::string GeometryContent::describeChanges(const GeometryContent& old) const
{
  try
  {
    std::ostringstream out;
    if (allLevelsRead && old.allLevelsRead)
    {
      describeSetChanges(out,"times",old.times,times);
      describeSetChanges(out,"parameters",old.paramKeys,paramKeys);
    }
    for (const auto& oldLevel : old.levels)
    {
      auto it = levels.find(oldLevel.first);
      if (it == levels.end() || it->second == oldLevel.second)
        continue;
      const std::string prefix = "level type " + std::to_string(oldLevel.first) + " ";
      describeSetChanges(out,(prefix + "times").c_str(),oldLevel.second.times,it->second.times);
      describeSetChanges(out,(prefix + "parameters").c_str(),oldLevel.second.paramKeys,it->second.paramKeys);
      describeSetChanges(out,(prefix + "levels").c_str(),oldLevel.second.levels,it->second.levels);
    }
    return out.str();
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Read the content of the level types (and of all levels if requested) which are not yet in the content. Returns false if a request to the content server failed. */

bool Engine::readGeometryContent(const T::GeometryInfo& geom,const std::set<T::ParamLevelId>& levelIdList,bool allLevels,ContentServer::ServiceInterface& contentServer,GeometryContent& content) const
{
  try
  {
    bool ok = true;
    auto check = [&ok](int result) { ok = ok && (result == ContentServer::Result::OK); };

    for (T::ParamLevelId levelId : levelIdList)
    {
      if (content.levels.find(levelId) != content.levels.end())
        continue;

      GeometryContent::Level level;
      check(contentServer.getContentTimeListByGenerationGeometryAndLevelId(0,geom.mGenerationId,geom.mGeometryId,levelId,level.times));
      if (!level.times.empty())
      {
        check(contentServer.getContentParamKeyListByGenerationGeometryAndLevelId(0,geom.mGenerationId,geom.mGeometryId,levelId,T::ParamKeyTypeValue::FMI_NAME,level.paramKeys));
        check(contentServer.getContentLevelListByGenerationGeometryAndLevelId(0,geom.mGenerationId,geom.mGeometryId,levelId,level.levels));
      }
      content.levels.emplace(levelId,std::move(level));
    }

    if (allLevels && !content.allLevelsRead)
    {
      check(contentServer.getContentTimeListByGenerationAndGeometryId(0,geom.mGenerationId,geom.mGeometryId,content.times));
      check(contentServer.getContentParamKeyListByGenerationAndGeometryId(0,geom.mGenerationId,geom.mGeometryId,T::ParamKeyTypeValue::FMI_NAME,content.paramKeys));
      content.allLevelsRead = true;
    }
    return ok;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Get the content of a ready geometry for the metadata requests.

    The content is kept if the geometry is cacheable (the content server has its geometry
    information) and has a modification time: feeds which do not set the geometry information,
    such as filesys2smartmet, add files to ready generations without changing any modification
    time. A kept content is used while the modification times of the generation and the geometry
    stay the same, and read again and compared when its check time has passed. The check times
    are spread over the second half of the check interval so that the contents read at the same
    time are not all read again at the same time. */

GeometryContent_sptr Engine::getGeometryContent(const T::GenerationInfo& gInfo,const T::GeometryInfo& geom,bool cacheable,const std::set<T::ParamLevelId>& levelIdList,bool allLevels,ContentServer::ServiceInterface& contentServer) const
{
  try
  {
    if (!cacheable || mMetadataCheckInterval == 0 || geom.mModificationTime == 0)
    {
      auto content = std::make_shared<GeometryContent>();
      readGeometryContent(geom,levelIdList,allLevels,contentServer,*content);
      return content;
    }

    const auto key = std::make_tuple(geom.mGenerationId,geom.mGeometryId,geom.mLevelId);
    const time_t now = time(nullptr);

    GeometryContent_sptr old;
    {
      std::lock_guard<std::mutex> lock(mGeometryContentCache_mutex);
      auto it = mGeometryContentCache.find(key);
      if (it != mGeometryContentCache.end())
        old = it->second;
    }

    const bool unchanged = old && old->generationModificationTime == gInfo.mModificationTime &&
                           old->geometryModificationTime == geom.mModificationTime;
    const bool recheck = unchanged && now >= old->checkTime;

    std::shared_ptr<GeometryContent> content;
    bool ok = true;

    if (unchanged && !recheck)
    {
      bool complete = (!allLevels || old->allLevelsRead);
      for (auto it = levelIdList.begin(); complete && it != levelIdList.end(); ++it)
        complete = (old->levels.find(*it) != old->levels.end());
      if (complete)
        return old;

      // Read the level types or all levels not yet read
      content = std::make_shared<GeometryContent>(*old);
      ok = readGeometryContent(geom,levelIdList,allLevels,contentServer,*content);
    }
    else
    {
      content = std::make_shared<GeometryContent>();
      content->generationModificationTime = gInfo.mModificationTime;
      content->geometryModificationTime = geom.mModificationTime;

      static thread_local std::minstd_rand generator(
          static_cast<std::minstd_rand::result_type>(now ^ std::hash<std::thread::id>{}(std::this_thread::get_id())));
      std::uniform_int_distribution<uint> spread(0, mMetadataCheckInterval / 2);
      content->checkTime = now + (mMetadataCheckInterval - mMetadataCheckInterval / 2) + spread(generator);
      content->readTime = now;

      // A recheck reads also the parts read earlier for other requests
      std::set<T::ParamLevelId> levels = levelIdList;
      bool all = allLevels;
      if (recheck)
      {
        for (const auto& level : old->levels)
          levels.insert(level.first);
        all = all || old->allLevelsRead;
      }

      ok = readGeometryContent(geom,levels,all,contentServer,*content);

      if (ok && recheck && !content->sameContent(*old))
      {
        std::cout << Spine::log_time_str() << " Grid-engine: the content of generation " << gInfo.mName
                  << " geometry " << geom.mGeometryId << " level type " << geom.mLevelId
                  << " changed without a change of its modification time "
                  << utcTimeFromTimeT(geom.mModificationTime) << " during the " << (now - old->readTime)
                  << " s since it was read:" << content->describeChanges(*old) << std::endl;
      }
    }

    // No content at all is not kept: the content cache returns no content while it is reloaded
    bool empty = !content->allLevelsRead || content->times.empty();
    for (auto it = content->levels.begin(); empty && it != content->levels.end(); ++it)
      empty = it->second.times.empty();

    if (ok && !empty)
    {
      std::lock_guard<std::mutex> lock(mGeometryContentCache_mutex);
      mGeometryContentCache[key] = content;
    }

    return content;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Remove the kept contents of the generations which no longer exist (the caller holds the producer info lock). */

void Engine::removeOldGeometryContents() const
{
  try
  {
    std::set<T::GenerationId> generations;
    uint len = mGenerationInfoList.getLength();
    for (uint t = 0; t < len; t++)
    {
      T::GenerationInfo *gInfo = mGenerationInfoList.getGenerationInfoByIndex(t);
      if (gInfo != nullptr)
        generations.insert(gInfo->mGenerationId);
    }

    std::lock_guard<std::mutex> lock(mGeometryContentCache_mutex);
    for (auto it = mGeometryContentCache.begin(); it != mGeometryContentCache.end();)
    {
      if (generations.find(std::get<0>(it->first)) == generations.end())
        it = mGeometryContentCache.erase(it);
      else
        ++it;
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Get engine metadata. */

std::list<MetaData> Engine::getEngineMetadata(const char *producerName) const
{
  FUNCTION_TRACE
  try
  {
    std::list<MetaData> metaDataList;
    if (!mEnabled)
      return metaDataList;

    updateProducerAndGenerationList();

    T::GeometryInfoList tmpGeometryInfoList;

    ContentServer_sptr contentServer = getContentServer_sptr();
    time_t currentTime = time(nullptr);
    AutoReadLock lock(&mProducerInfoList_modificationLock);

    uint len = mProducerInfoList.getLength();
    for (uint t = 0; t < len; t++)
    {
      T::ProducerInfo* pInfo = mProducerInfoList.getProducerInfoByIndex(t);

      if (!producerName || producerName[0] == '\0' || strcasecmp(producerName, pInfo->mName.c_str()) == 0)
        addProducerMetaData(metaDataList,*pInfo,*contentServer,currentTime);
    }

    removeOldGeometryContents();

    return metaDataList;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}





/*! \brief Engine: Get cache stats. */

void Engine::getCacheStats(Fmi::Cache::CacheStatistics& statistics) const
{
  try
  {
    if (!mEnabled)
      return;

    auto cs = getContentServer_sptr();
    if (cs)
      cs->getCacheStats(statistics);


    GRID::valueCache.getCacheStats(statistics);

    auto ds = getDataServer_sptr();
    if (ds)
      ds->getCacheStats(statistics);

    auto qs =getQueryServer_sptr();
    if (qs)
      qs->getCacheStats(statistics);
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}





/*! \brief Engine: Get cache stats. */

Fmi::Cache::CacheStatistics Engine::getCacheStats() const
{
  try
  {
    Fmi::Cache::CacheStatistics stat;
    getCacheStats(stat);
    return stat;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}




/*! \brief Engine: Get state attributes. */

void Engine::getStateAttributes(const std::shared_ptr<T::AttributeNode>& parent)
{
  try
  {
    if (!mEnabled)
      return;

    auto configuration = parent->addAttribute("Configuration");
    configuration->addAttribute("Configuration file",mConfigurationFile_name);

    auto mm = parent->addAttribute("Memory mapper");
    memoryMapper.getStateAttributes(mm);

    auto modules = parent->addAttribute("Modules");

    // ### Content Server

    auto contentServer = modules->addAttribute("Content Server");
    auto contentSource = contentServer->addAttribute("Content Source");
    //mContentServer->getStateAttributes(contentSource);

    if (mContentServerCache)
    {
      auto contentCache = contentServer->addAttribute("Content Cache");
      mContentServerCache->getStateAttributes(contentCache);
    }

    // ### Data Server

    auto dataServer = parent->addAttribute("Data Server");
    mDataServer->getStateAttributes(dataServer);

    // ### Query Server

    auto queryServer = parent->addAttribute("Query Server");
    mQueryServer->getStateAttributes(queryServer);
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}



/*! \brief Engine: Get fmi parameter level id. */

T::ParamLevelId Engine::getFmiParameterLevelId(T::ProducerId producerId, int level) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return 0;

    AutoReadLock lock(&mProducerInfoList_modificationLock);

    uint len = mLevelInfoList.getLength();
    for (uint t = 0; t < len; t++)
    {
      T::LevelInfo* levelInfo = mLevelInfoList.getLevelInfoByIndex(t);
      if (levelInfo != nullptr && levelInfo->mProducerId == producerId)
      {
        if (levelInfo->mParameterLevel == level)
          return levelInfo->mFmiParameterLevelId;
      }
    }
    return 0;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get the names the parameter mappings of the producer give to its FMI parameters, by FMI parameter name. Mappings excluded from searches are left out, as queries do not find them either. */

void Engine::getParameterMappingNames(const std::string& producerName,const std::set<std::string>& fmiParameterNames,std::map<std::string,std::set<std::string>>& mappingNames) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled || !mParameterMappingDefinitions)
      return;

    AutoReadLock lock(&mParameterMappingDefinitions_modificationLock);

    for (const auto& fmiName : fmiParameterNames)
    {
      QueryServer::ParameterMapping_vec mappings;
      for (auto& mf : *mParameterMappingDefinitions)
        mf.getMappingsByParamKey(producerName,T::ParamKeyTypeValue::FMI_NAME,fmiName,-1,-1,-1,mappings);

      for (auto& mf : mParameterAliasMappings)
        mf.getMappingsByParamKey(producerName,T::ParamKeyTypeValue::FMI_NAME,fmiName,-1,-1,-1,mappings);

      for (const auto& mapping : mappings)
      {
        if (mapping.mSearchEnabled && strcasecmp(fmiName.c_str(),mapping.mParameterName.c_str()) != 0)
          mappingNames[fmiName].insert(mapping.mParameterName);
      }
    }
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Producer",producerName);
    throw exception;
  }
}

/*! \brief Engine: Get producer list. */

void Engine::getProducerList(string_vec& producerList) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return;

    mQueryServer->getProducerList(0, producerList);
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get producer info by name. */

bool Engine::getProducerInfoByName(const std::string& name, T::ProducerInfo& producerInfo) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return false;

    AutoReadLock lock(&mProducerInfoList_modificationLock);
    return mProducerInfoList.getProducerInfoByName(name, producerInfo);
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

/*! \brief Engine: Get producer info by id. */

bool Engine::getProducerInfoById(T::ProducerId producerId, T::ProducerInfo& producerInfo) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return false;

    AutoReadLock lock(&mProducerInfoList_modificationLock);
    return mProducerInfoList.getProducerInfoById(producerId, producerInfo);
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

/*! \brief Engine: Get generation info by id. */

bool Engine::getGenerationInfoById(T::GenerationId generationId, T::GenerationInfo& generationInfo)
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return false;

    AutoReadLock lock(&mProducerInfoList_modificationLock);
    return mGenerationInfoList.getGenerationInfoById(generationId, generationInfo);
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}

/*! \brief Engine: Get producer parameter level list. */

void Engine::getProducerParameterLevelList(const std::string& producerName, T::ParamLevelId fmiParamLevelId, double multiplier, std::set<double>& levels) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return;

    AutoReadLock lock(&mProducerInfoList_modificationLock);

    std::vector < std::string > nameList;
    getProducerNameList(producerName, nameList);

    for (auto& pname : nameList)
    {
      T::ProducerInfo *producerInfo = mProducerInfoList.getProducerInfoByName(pname);
      if (producerInfo != nullptr)
      {
        std::string fmiParameterName;
        uint len = mLevelInfoList.getLength();
        for (uint t = 0; t < len; t++)
        {
          T::LevelInfo* levelInfo = mLevelInfoList.getLevelInfoByIndex(t);
          if (levelInfo != nullptr && levelInfo->mProducerId == producerInfo->mProducerId && levelInfo->mFmiParameterLevelId == fmiParamLevelId
              && (fmiParameterName.empty() || levelInfo->mFmiParameterName == fmiParameterName))
          {
            fmiParameterName = levelInfo->mFmiParameterName;
            levels.insert(levelInfo->mParameterLevel * multiplier);
          }
        }

        if (!levels.empty())
          return;
      }
    }
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get producer parameter level id list. */

void Engine::getProducerParameterLevelIdList(const std::string& producerName, std::set<T::ParamLevelId>& levelIdList) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return;

    AutoReadLock lock(&mProducerInfoList_modificationLock);

    std::vector < std::string > nameList;
    getProducerNameList(producerName, nameList);

    for (auto& pname : nameList)
    {
      T::ProducerInfo *producerInfo = mProducerInfoList.getProducerInfoByName(pname);
      if (producerInfo != nullptr)
      {
        std::string fmiParameterName;
        uint len = mLevelInfoList.getLength();
        for (uint t = 0; t < len; t++)
        {
          T::LevelInfo* levelInfo = mLevelInfoList.getLevelInfoByIndex(t);
          if (levelInfo != nullptr && levelInfo->mProducerId == producerInfo->mProducerId)
          {
            // if (levelIdList.find(levelInfo->mFmiParameterLevelId) == levelIdList.end())
            levelIdList.insert(levelInfo->mFmiParameterLevelId);
          }
        }

        if (!levelIdList.empty())
          return;
      }
    }
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}




/*! \brief Engine: Get producer level id list. */

void Engine::getProducerLevelIdList(T::ProducerId producerId, std::set<T::ParamLevelId>& levelIdList) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return;

    // AutoReadLock lock(&mProducerInfoList_modificationLock);

    uint len = mLevelInfoList.getLength();
    for (uint t = 0; t < len; t++)
    {
      T::LevelInfo* levelInfo = mLevelInfoList.getLevelInfoByIndex(t);
      if (levelInfo != nullptr && levelInfo->mProducerId == producerId)
      {
        levelIdList.insert(levelInfo->mFmiParameterLevelId);
      }
    }
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}




/*! \brief Engine: Load unit conversion file. */

void Engine::loadUnitConversionFile()
{
  FUNCTION_TRACE
  try
  {
    if (mShutdownRequested)
      return;

    std::ifstream file(mUnitConversionFile);
    if (!file)
    {
      Fmi::Exception exception(BCP, "Cannot open the unit conversion file!");
      exception.addParameter("Filename", mUnitConversionFile);
      throw exception;
    }

    mUnitConversions.clear();

    std::string line;
    while (std::getline(file, line))
    {
      if (line.empty() || line[0] == '#')
        continue;

      std::vector<std::string> fields;
      std::string field;
      bool inQuotes = false;
      for (char c : line)
      {
        if (c == '"')
          inQuotes = !inQuotes;
        else if (c == ';' && !inQuotes)
        {
          fields.push_back(field);
          field.clear();
        }
        else
          field += c;
      }
      fields.push_back(field);

      if (fields.size() >= 4)
      {
        QueryServer::UnitConversion rec;
        rec.mSourceUnit = fields[0];
        rec.mTargetUnit = fields[1];
        rec.mConversionFunction = fields[2];
        rec.mReverseConversionFunction = fields[3];
        mUnitConversions.push_back(rec);
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Load mappings. */

void Engine::loadMappings(QueryServer::ParamMappingFile_vec& parameterMappings,
                          QueryServer::ParamMappingFile_vec& parameterAliasMappings)
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return;

    if (!mUnitConversionFile.empty())
      loadUnitConversionFile();

    for (auto& mParameterMappingDefinitions_filename : mParameterMappingDefinitions_filenames)
    {
      QueryServer::ParameterMappingFile mapping(mParameterMappingDefinitions_filename);
      parameterMappings.emplace_back(mapping);
    }

    for (auto& parameterMapping : parameterMappings)
    {
      // Loading parameter mappings if the mapping file exists and it is not empty.
      if (getFileSize(parameterMapping.getFilename().c_str()) > 0)
      {
        parameterMapping.init();

        for (auto& mParameterMappingAliasDefinitions_filename : mParameterMappingAliasDefinitions_filenames)
        {
          if (mParameterMappingAliasDefinitions_filename == parameterMapping.getFilename())
          {
            QueryServer::ParameterMapping_vec aliasMappings;
            parameterMapping.getAliasMappings(aliasMappings,mUnitConversions);

            QueryServer::ParameterMappingFile mapping;
            mapping.setParameterMappings(aliasMappings);
            parameterAliasMappings.emplace_back(mapping);
          }
        }
      }
    }
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}





/*! \brief Engine: Get analysis times. */

void Engine::getAnalysisTimes(std::vector<std::vector<std::string>>& table) const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return;

    if (mProducerStatusFile.empty())
      return;

    table.clear();
    ContentServer_sptr contentServer = getContentServer_sptr();
    time_t currentTime = time(nullptr);

    AutoReadLock lock(&mProducerInfoList_modificationLock);
    uint plen = mProducerInfoList.getLength();
    for (uint p=0; p<plen; p++)
    {
      T::ProducerInfo *pInfo = mProducerInfoList.getProducerInfoByIndex(p);
      T::GenerationInfoList generationInfoList;
      mGenerationInfoList.getGenerationInfoListByProducerId(pInfo->mProducerId,generationInfoList);
      uint len = generationInfoList.getLength();
      for (uint g = 0; g < len; g++)
      {
        T::GenerationInfo *gInfo = generationInfoList.getGenerationInfoByIndex(g);
         time_t deletionTime = gInfo->mDeletionTime;

        if (gInfo->mStatus == T::GenerationInfo::Status::Ready)
        {
          if (deletionTime == 0 || (currentTime + 120) < deletionTime)
          {
            std::set<std::string> contentTimeList;
            contentServer->getContentTimeListByGenerationId(0,gInfo->mGenerationId,contentTimeList);

            uint slen = contentTimeList.size();
            if (slen > 0)
            {
              auto first = contentTimeList.begin();
              auto last = contentTimeList.rbegin();
              //printf("%s:%s:%s:%s:%u\n",pInfo->mName.c_str(),gInfo->mAnalysisTime.c_str(),first->c_str(),last->c_str(),slen);

              std::vector<std::string> vec;
              vec.push_back(pInfo->mName);
              vec.push_back(gInfo->mAnalysisTime);
              vec.push_back(*first);
              vec.push_back(*last);
              vec.push_back(std::to_string(slen));

              table.push_back(vec);
            }
          }
        }
      }
    }
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}


/*! \brief Engine: Get ext analysis times. */

/*! \brief Engine: Count the ready generations of the producer by analysis time. Returns false if the producer is not found. */

bool Engine::countReadyGenerations(const std::string& producerName,time_t currentTime,std::map<std::string,uint>& counterList,std::map<std::string,T::GenerationId>& generationList) const
{
  try
  {
    AutoReadLock lock(&mProducerInfoList_modificationLock);
    T::ProducerInfo *pInfo = mProducerInfoList.getProducerInfoByName(producerName);
    if (!pInfo)
    {
      //printf("PRODUCER [%s] NOT FOUND\n",(*rec)[t].c_str());
      return false;
    }

    //printf("PRODUCER %s\n",pInfo->mName.c_str());
    T::GenerationInfoList generationInfoList;
    mGenerationInfoList.getGenerationInfoListByProducerId(pInfo->mProducerId,generationInfoList);
    //printf("GENERATIONS %u/%u\n",generationInfoList.getLength(),mGenerationInfoList.getLength());

    uint len = generationInfoList.getLength();
    for (uint g = 0; g < len; g++)
    {
      T::GenerationInfo *gInfo = generationInfoList.getGenerationInfoByIndex(g);
      time_t deletionTime = gInfo->mDeletionTime;

      if (gInfo->mStatus == T::GenerationInfo::Status::Ready)
      {
        if (deletionTime == 0 || (currentTime + 120) < deletionTime)
        {
          auto p = counterList.find(gInfo->mAnalysisTime);
          if (p != counterList.end())
            p->second++;
          else
          {
            counterList.insert(std::pair<std::string,uint>(gInfo->mAnalysisTime,1));
            generationList.insert(std::pair<std::string,T::GenerationId>(gInfo->mAnalysisTime,gInfo->mGenerationId));
          }
        }
      }
    }
    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Add the analysis time rows of the record whose all producers have the analysis time. */

void Engine::addAnalysisTimeRows(const std::vector<std::string>& record,const std::map<std::string,uint>& counterList,const std::map<std::string,T::GenerationId>& generationList,ContentServer::ServiceInterface& contentServer,std::vector<std::vector<std::string>>& table) const
{
  try
  {
    uint sz = record.size();
    for (const auto& it : counterList)
    {
      if (it.second == (sz-1))
      {
        auto g = generationList.find(it.first);
        if (g != generationList.end())
        {
          std::set<std::string> contentTimeList;
          contentServer.getContentTimeListByGenerationId(0,g->second,contentTimeList);

          uint slen = contentTimeList.size();
          if (slen > 0)
          {
            auto first = contentTimeList.begin();
            auto last = contentTimeList.rbegin();
            //printf("%s:%s:%s:%s:%u\n",(*rec)[0].c_str(),it->first.c_str(),first->c_str(),last->c_str(),slen);

            std::vector<std::string> vec;
            vec.push_back(record[0]);
            vec.push_back(it.first);
            vec.push_back(*first);
            vec.push_back(*last);
            vec.push_back(std::to_string(slen));

            table.push_back(vec);
          }
        }
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



void Engine::getExtAnalysisTimes(std::vector<std::vector<std::string>>& table) const
{
  FUNCTION_TRACE
  try
  {
    //printf("\n\n**************** ANALYSIS TIMES %s *****************************\n",mProducerStatusFile.c_str());

    if (!mEnabled)
      return;

    if (mProducerStatusFile.empty())
      return;

    table.clear();
    ContentServer_sptr contentServer = getContentServer_sptr();

    std::vector<std::vector<std::string>> records;
    readCsvFile(mProducerStatusFile.c_str(),records);

    time_t currentTime = time(nullptr);

    //printf("RECORDS %ld\n",records.size());
    for (auto& record : records)
    {
      uint sz = record.size();
      bool available = true;
      std::map<std::string,uint> counterList;
      std::map<std::string,T::GenerationId> generationList;
      for (uint t=1; t<sz && available; t++)
        available = countReadyGenerations(record[t],currentTime,counterList,generationList);

      addAnalysisTimeRows(record,counterList,generationList,*contentServer,table);
    }
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}



/*! \brief Engine: Clear mappings. */

void Engine::clearMappings()
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return;

    QueryServer::ParamMappingFile_vec parameterMappings;

    if (!mParameterMappingDefinitions_autoFile_fmi.empty())
      openMappingFile(mParameterMappingDefinitions_autoFile_fmi);

    if (!mParameterMappingDefinitions_autoFile_newbase.empty())
      openMappingFile(mParameterMappingDefinitions_autoFile_newbase);

    if (!mParameterMappingDefinitions_autoFile_netCdf.empty())
      openMappingFile(mParameterMappingDefinitions_autoFile_netCdf);
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Update mappings. */

void Engine::updateMappings()
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return;

    time_t currentTime = time(nullptr);

    if ((currentTime - mParameterMappingDefinitions_updateTime) < 300)
      return;

    mParameterMappingDefinitions_updateTime = currentTime;

    auto parameterMappings = std::make_unique<QueryServer::ParamMappingFile_vec>();
    QueryServer::ParamMappingFile_vec parameterAliasMappings;

    loadMappings(*parameterMappings, parameterAliasMappings);

    if (parameterMappings->empty())
      return;

    auto paramTable = std::make_unique<Spine::Table>();
    if (!mParameterMappingDefinitions_autoFile_fmi.empty())
    {
      updateMappings(T::ParamKeyTypeValue::FMI_NAME, mParameterMappingDefinitions_autoFileKeyType, mParameterMappingDefinitions_autoFile_fmi, *parameterMappings, *paramTable);
    }

    if (!mParameterMappingDefinitions_autoFile_newbase.empty())
    {
      updateMappings(T::ParamKeyTypeValue::NEWBASE_NAME, mParameterMappingDefinitions_autoFileKeyType, mParameterMappingDefinitions_autoFile_newbase, *parameterMappings,
          *paramTable);
    }

    if (!mParameterMappingDefinitions_autoFile_netCdf.empty())
    {
      updateMappings(T::ParamKeyTypeValue::NETCDF_NAME, mParameterMappingDefinitions_autoFileKeyType, mParameterMappingDefinitions_autoFile_netCdf, *parameterMappings,
          *paramTable);
    }

    // The automatically generated mapping files were loaded before they were updated above.
    // They are loaded again, otherwise the new mappings would be missing until the next update
    // (and all of them after a start, which empties the files).

    if (!mParameterMappingDefinitions_autoFile_fmi.empty() || !mParameterMappingDefinitions_autoFile_newbase.empty() ||
        !mParameterMappingDefinitions_autoFile_netCdf.empty())
    {
      parameterMappings = std::make_unique<QueryServer::ParamMappingFile_vec>();
      parameterAliasMappings.clear();
      loadMappings(*parameterMappings, parameterAliasMappings);
    }

    AutoWriteLock lock(&mParameterMappingDefinitions_modificationLock);
    mParameterMappingDefinitions.reset(parameterMappings.release());
    mParameterAliasMappings = std::move(parameterAliasMappings);
    mParameterTable.reset(paramTable.release());
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Open mapping file. */

std::ofstream Engine::openMappingFile(const std::string& mappingFile)
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return {};

    std::ofstream file(mappingFile);
    if (!file)
    {
      Fmi::Exception exception(BCP, "Cannot open a mapping file for writing!");
      exception.addParameter("Filename", mappingFile);
      throw exception;
    }

    file <<
      "# This file is automatically generated by the grid engine. The file contains\n"
      "# mappings for the parameters found from the content server, which do not have\n"
      "# mappings already defined. The point is that the query server cannot find \n"
      "# requested parameters without mappings. On the other hand, the order of the mappings\n"
      "# is also the search order of the parameters that do not contain complete search \n"
      "# information (parameterIdType,levelIdType,levelId,level,etc.)\n"
      "# \n"
      "# If you want to change some of the mappings or their order, then you should move\n"
      "# them to a permanent mapping file (which is not automatically overridden.\n"
      "# \n"
      "# FIELDS:\n"
      "#  1) Producer name\n"
      "#  2) Mapping name\n"
      "#  3) Parameter id type:\n"
      "#         1 = FMI_ID\n"
      "#         2 = FMI_NAME\n"
      "#         3 = GRIB_ID\n"
      "#         4 = NEWBASE_ID\n"
      "#         5 = NEWBASE_NAME\n"
      "#         6 = NETCDF_NAME\n"
      "#  4) Parameter id / name\n"
      "#  5) Geometry id\n"
      "#  6) Parameter level id type:\n"
      "#         1 = FMI\n"
      "#         2 = GRIB1\n"
      "#         3 = GRIB2\n"
      "#  7) Level id\n"
      "#         FMI level identifiers:\n"
      "#            1 Gound or water surface\n"
      "#            2 Pressure level\n"
      "#            3 Hybrid level\n"
      "#            4 Altitude\n"
      "#            5 Top of atmosphere\n"
      "#            6 Height above ground in meters\n"
      "#            7 Mean sea level\n"
      "#            8 Entire atmosphere\n"
      "#            9 Depth below land surface\n"
      "#            10 Depth below some surface\n"
      "#            11 Level at specified pressure difference from ground to level\n"
      "#            12 Max equivalent potential temperature level\n"
      "#            13 Layer between two metric heights above ground\n"
      "#            14 Layer between two depths below land surface\n"
      "#            15 Isothermal level, temperature in 1/100 K\n"
      "#  8) Level\n"
      "#  9) Area interpolation method\n"
      "#         0 = None\n"
      "#         1 = Linear\n"
      "#         2 = Nearest\n"
      "#         3 = Min\n"
      "#         4 = Max\n"
      "#         9 = Landscape\n"
      "#         10 = Forbidden\n"
      "#         500..999 = List\n"
      "#         1000..65535 = External (interpolated by an external function)\n"
      "# 10) Time interpolation method\n"
      "#         0 = None\n"
      "#         1 = Linear\n"
      "#         2 = Nearest\n"
      "#         3 = Min\n"
      "#         4 = Max\n"
      "#         6 = Previous\n"
      "#         7 = Next\n"
      "#         1000..65535 = External (interpolated by an external function)\n"
      "# 11) Level interpolation method\n"
      "#         0 = None\n"
      "#         1 = Linear\n"
      "#         2 = Nearest\n"
      "#         3 = Min\n"
      "#         4 = Max\n"
      "#         5 = Logarithmic\n"
      "#         6 = Previous\n"
      "#         7 = Next\n"
      "#         1000..65535 = External (interpolated by an external function)\n"
      "# 12) Group flags\n"
      "#         bit 0 = Climatological parameter (=> ignore year when searching)\n"
      "#         bit 1 = Global parameter (=> ignore timestamp when searching, for example LandSeaMask)\n"
      "# 13) Search match (Can this mapping used when searching mappings for incomplete parameters)\n"
      "#         E = Enabled\n"
      "#         D = Disabled\n"
      "#         I = Ignore\n"
      "# 14) Mapping function (enables data conversions during the mapping)\n"
      "# 15) Reverse mapping function\n"
      "# 16) Default precision\n"
      "# \n";

    return file;
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}



namespace
{
bool filesEqual(const char *filename1,const char *filename2)
{
  FUNCTION_TRACE
  try
  {
    if (getFileSize(filename1) != getFileSize(filename2))
      return false;

    std::ifstream f1(filename1, std::ios::binary);
    if (!f1)
    {
      Fmi::Exception exception(BCP, "Cannot open a file for reading!");
      exception.addParameter("Filename", filename1);
      throw exception;
    }

    std::ifstream f2(filename2, std::ios::binary);
    if (!f2)
    {
      Fmi::Exception exception(BCP, "Cannot open a file for reading!");
      exception.addParameter("Filename", filename2);
      throw exception;
    }

    return std::equal(
        std::istreambuf_iterator<char>(f1), std::istreambuf_iterator<char>(),
        std::istreambuf_iterator<char>(f2));
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    throw exception;
  }
}
}  // namespace




/*! \brief Engine: Write one new auto-mapping entry to the mapping file. */

void Engine::writeMappingLine(std::ofstream& file,
                              std::vector<std::string>& pl,
                              const std::string& level,
                              char searchFlag,
                              T::ParamKeyType sourceParameterKeyType,
                              T::ParamKeyType targetParameterKeyType)
{
  try
  {
    file << pl[0] << ";" << pl[1] << ";" << pl[2] << ";" << pl[3] << ";"
         << pl[4] << ";" << pl[5] << ";" << pl[6] << ";" << level << ";";

    Identification::FmiParameterDef paramDef;

    bool mappingFound = false;
    if (targetParameterKeyType == T::ParamKeyTypeValue::FMI_NAME)
      mappingFound = Identification::gridDef.getFmiParameterDefByName(pl[3], paramDef);
    else if (targetParameterKeyType == T::ParamKeyTypeValue::FMI_ID)
      mappingFound = Identification::gridDef.getFmiParameterDefById(toUInt32(pl[3]), paramDef);
    else if (targetParameterKeyType == T::ParamKeyTypeValue::NEWBASE_ID)
      mappingFound = Identification::gridDef.getFmiParameterDefByNewbaseId(toUInt32(pl[3]), paramDef);
    else if (targetParameterKeyType == T::ParamKeyTypeValue::NETCDF_NAME)
      mappingFound = Identification::gridDef.getFmiParameterDefByNetCdfName(pl[3], paramDef);

    if (!mappingFound)
    {
      file << "1;1;1;0;D;;;;\n";
      return;
    }

    if (paramDef.mAreaInterpolationMethod >= 0)
      file << paramDef.mAreaInterpolationMethod << ";";
    else
      file << ";";

    if (paramDef.mTimeInterpolationMethod >= 0)
      file << paramDef.mTimeInterpolationMethod << ";";
    else
      file << ";";

    if (paramDef.mLevelInterpolationMethod >= 0)
      file << paramDef.mLevelInterpolationMethod << ";";
    else
      file << ";";

    file << "0;" << searchFlag << ";";

    if (sourceParameterKeyType == T::ParamKeyTypeValue::NEWBASE_ID || sourceParameterKeyType == T::ParamKeyTypeValue::NEWBASE_NAME)
    {
      Identification::FmiParameterId_newbase paramMapping;
      if (Identification::gridDef.getNewbaseParameterMappingByFmiId(paramDef.mFmiParameterId, paramMapping))
      {
        file << paramMapping.mConversionFunction << ";";
        file << paramMapping.mReverseConversionFunction << ";";
      }
      else
      {
        file << ";;";
      }
    }
    else if (sourceParameterKeyType == T::ParamKeyTypeValue::NETCDF_NAME)
    {
      Identification::FmiParameterId_netCdf paramMapping;
      if (Identification::gridDef.getNetCdfParameterMappingByFmiId(paramDef.mFmiParameterId, paramMapping))
      {
        file << paramMapping.mConversionFunction << ";";
        file << paramMapping.mReverseConversionFunction << ";";
      }
      else
      {
        file << ";;";
      }
    }
    else
    {
      file << ";;";
    }

    if (paramDef.mDefaultPrecision >= 0)
      file << (int)paramDef.mDefaultPrecision << ";";
    else
      file << ";";

    file << "\n";
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: The state of a parameter mapping file update. */

struct Engine::MappingUpdateState
{
  MappingUpdateState(T::ParamKeyType theSourceParameterKeyType,T::ParamKeyType theTargetParameterKeyType,const std::string& theMappingFile,
      const std::string& theTmpMappingFile,QueryServer::ParamMappingFile_vec& theParameterMappings,Spine::Table& theParamTable)
  : sourceParameterKeyType(theSourceParameterKeyType),
    targetParameterKeyType(theTargetParameterKeyType),
    mappingFile(theMappingFile),
    tmpMappingFile(theTmpMappingFile),
    parameterMappings(theParameterMappings),
    paramTable(theParamTable),
    row(theParamTable.maxj())
  {
  }

  T::ParamKeyType sourceParameterKeyType;
  T::ParamKeyType targetParameterKeyType;
  const std::string& mappingFile;
  const std::string& tmpMappingFile;
  QueryServer::ParamMappingFile_vec& parameterMappings;
  Spine::Table& paramTable;
  std::size_t row;
  uint numOfNewMappings = 0;
  std::unordered_set < std::string > mapList;
  std::unordered_set < std::string > searchList;
  std::unordered_set < std::string > pList;
  std::ofstream file;
};



namespace
{
/*! \brief Adds the parameter definition row of the producer parameter (pl[0] = producer, pl[1] = parameter) to the table. */

void addParamTableRow(Spine::Table& paramTable,std::size_t& row,const std::vector<std::string>& pl)
{
  paramTable.set(0, row, std::to_string(row + 1));
  paramTable.set(1, row, pl[0]);
  paramTable.set(2, row, pl[1]);

  Identification::FmiParameterDef paramDef;
  if (Identification::gridDef.getFmiParameterDefByName(pl[1], paramDef))
  {
    paramTable.set(3, row, std::to_string(paramDef.mFmiParameterId));

    Identification::NewbaseParameterDef nbDef;
    Identification::gridDef.getNewbaseParameterDefByFmiId(paramDef.mFmiParameterId, nbDef);
    paramTable.set(4, row, nbDef.mParameterName);
    paramTable.set(5, row, std::to_string(nbDef.mNewbaseParameterId));

    paramTable.set(6, row, paramDef.mParameterUnits);
    paramTable.set(7, row, paramDef.mParameterDescription);
  }

  row++;
}



/*! \brief Checks whether the mapping is defined in the other mapping files (found) or the parameter can be searched (searchEnabled). */

void findOtherMapping(QueryServer::ParamMappingFile_vec& parameterMappings,const std::string& mappingFile,QueryServer::ParameterMapping& m,
    const std::unordered_set<std::string>& searchList,const std::string& searchKey,bool& found,bool& searchEnabled)
{
  for (auto it = parameterMappings.begin(); it != parameterMappings.end() && !found; ++it)
  {
    if (it->getFilename() == mappingFile)
      continue;

    if (it->getMapping(m) != nullptr)
    {
      found = true;
    }
    else
    {
      if (searchList.find(searchKey) != searchList.end())
      {
        searchEnabled = true;
      }
      else
      {
        QueryServer::ParameterMapping_vec vec;
        it->getMappings(m.mProducerName, m.mParameterName, m.mGeometryId, true, vec);
        if (!vec.empty())
        {
          searchEnabled = true;
        }
      }
    }
  }
}
}  // namespace



/*! \brief Engine: Adds the producer parameter (';' separated info) to the mapping file update. */

void Engine::addParameterMapping(const std::string& info,MappingUpdateState& state)
{
  try
  {
    std::vector < std::string > pl;
    splitString(info.c_str(), ';', pl);
    if (pl.size() < 8)
      return;

    bool simplifiedLevel = false;

    QueryServer::ParameterMapping m;
    m.mProducerName = pl[0];
    m.mParameterName = pl[1];
    m.mParameterKeyType = toUInt8(pl[2].c_str());
    m.mParameterKey = pl[3];
    m.mGeometryId = toInt32(pl[4].c_str());
    //m.mParameterLevelIdType = toUInt8(pl[5].c_str());
    m.mParameterLevelId = toInt8(pl[6].c_str());
    if (mParameterMapping_simplifiedLevelIdSet.find(m.mParameterLevelId) != mParameterMapping_simplifiedLevelIdSet.end())
    {
      m.mParameterLevel = 0;
      simplifiedLevel = true;
    }
    else
      m.mParameterLevel = toInt32(pl[7].c_str());

    if (state.sourceParameterKeyType == T::ParamKeyTypeValue::FMI_NAME)
    {
      std::string tmp = pl[0] + ";" + pl[1];

      auto res = state.pList.insert(tmp);
      if (res.second)
        addParamTableRow(state.paramTable,state.row,pl);
    }

    std::string level = pl[7];
    if (simplifiedLevel)
      level = "*";

    std::string key = pl[0] + ";" + pl[1] + ";" + pl[2] + ";" + pl[3] + ";" + pl[4] + ";" + pl[5] + ";" + pl[6] + ";" + level + ";";
    std::string searchKey = m.mProducerName + ":" + m.mParameterName + ":" + std::to_string(m.mGeometryId);

    if (state.mapList.find(key) != state.mapList.end())
      return;

    state.mapList.insert(key);

    bool found = false;
    bool searchEnabled = false;
    findOtherMapping(state.parameterMappings,state.mappingFile,m,state.searchList,searchKey,found,searchEnabled);

    if (found)
      return;

    state.numOfNewMappings++;

    char s = 'D';
    if (!searchEnabled || (m.mParameterLevelId == 6 && m.mParameterLevel <= 10) || (m.mParameterLevelId == 1 && m.mParameterLevel == 0))
    {
      if (!simplifiedLevel)
        s = 'E';
    }

    // if (searchList.find(searchKey) == searchList.end())
    state.searchList.insert(searchKey);

    if (!state.file.is_open())
      state.file = openMappingFile(state.tmpMappingFile);

    writeMappingLine(state.file, pl, level, s, state.sourceParameterKeyType, state.targetParameterKeyType);
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Update mappings. */

void Engine::updateMappings(
    T::ParamKeyType sourceParameterKeyType,
    T::ParamKeyType targetParameterKeyType,
    const std::string& mappingFile,
    QueryServer::ParamMappingFile_vec& parameterMappings,
    Spine::Table& paramTable)
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return;

    if (Spine::Reactor::isShuttingDown())
      return;

    std::string tmpMappingFile = mappingFile + ".tmp." + std::to_string(getpid());

    ContentServer_sptr contentServer = getContentServer_sptr();

    T::SessionId sessionId = 0;

    T::ProducerInfoList producerInfoList;
    int result = contentServer->getProducerInfoList(sessionId, producerInfoList);
    if (result != 0)
    {
      std::cerr << __FILE__ << ":" << __LINE__ << ": The 'contentServer.getProducerInfoList()' service call returns an error!  Result : " << result << " : "
          << ContentServer::getResultString(result).c_str() << "\n";
      return;
    }

    MappingUpdateState state(sourceParameterKeyType, targetParameterKeyType, mappingFile, tmpMappingFile, parameterMappings, paramTable);
    std::ofstream& file = state.file;
    uint& numOfNewMappings = state.numOfNewMappings;

    uint plen = producerInfoList.getLength();
    for (uint t = 0; t < plen; t++)
    {
      if (Spine::Reactor::isShuttingDown())
        return;

      T::ProducerInfo* producerInfo = producerInfoList.getProducerInfoByIndex(t);
      std::set < std::string > infoList;

      int result = contentServer->getProducerParameterListByProducerId(sessionId, producerInfo->mProducerId, sourceParameterKeyType, targetParameterKeyType, infoList);
      if (result == 0)
      {
        for (const auto& it : infoList)
        {
          if (Spine::Reactor::isShuttingDown())
            return;

          addParameterMapping(it, state);
        }
      }
    }

    if (!file.is_open() && numOfNewMappings == 0)
    {
      // We found all mappings from the other files. That's why we should remove them
      // from the update file.
      file = openMappingFile(tmpMappingFile);
    }

    if (file.is_open())
      file.close();

    if (!filesEqual(tmpMappingFile.c_str(), mappingFile.c_str()))
    {
      if (rename(tmpMappingFile.c_str(), mappingFile.c_str()) != 0)
      {
        Fmi::Exception exception(BCP, "Failed to replace the mapping file");
        exception.addParameter("Mapping file", mappingFile);
        throw exception;
      }
    }
    else
      (void)remove(tmpMappingFile.c_str());
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Update processing. */

void Engine::updateProcessing()
{
  try
  {
    if (!mEnabled)
      return;

    ContentServer_sptr contentServer = getContentServer_sptr();
    while (!mShutdownRequested)
    {
      try
      {
        T::EventInfo eventInfo;
        int result = contentServer->getLastEventInfo(0, 0, eventInfo);
        if (result == ContentServer::Result::DATA_NOT_FOUND || result == ContentServer::Result::OK)
        {
          if (eventInfo.mServerTime > mContentServerStartTime)
          {
            if (mContentServerStartTime > 0)
            {
              // Content Server has been restarted. We should delete all cached information.

              {
                AutoWriteLock lock(&mProducerInfoList_modificationLock);
                mProducerInfoList.clear();
                mGenerationInfoList.clear();
                mGeometryInfoList.clear();
                mLevelInfoList.clear();
                mProducerInfoList_updateTime = 0;
                mLevelInfoList_lastUpdate = 0;
              }

              {
                AutoWriteLock lock(&mProducerHashMap_modificationLock);
                mProducerHashMap.clear();
              }

              {
                std::lock_guard<std::mutex> lock(mGeometryContentCache_mutex);
                mGeometryContentCache.clear();
              }
            }
          }
          mContentServerStartTime = eventInfo.mServerTime;
        }
      }
      catch (...)
      {
        Fmi::Exception exception(BCP, "Content server event check failed!", nullptr);
        exception.printError();
      }

      try
      {
        updateMappings();
      }
      catch (...)
      {
        Fmi::Exception exception(BCP, "Parameter mapping update failed!", nullptr);
        exception.printError();
      }

      try
      {
        updateProducerAndGenerationList();
      }
      catch (...)
      {
        Fmi::Exception exception(BCP, "Producer and generation list update failed!", nullptr);
        exception.printError();
      }

      try
      {
        checkConfiguration();
      }
      catch (...)
      {
        Fmi::Exception exception(BCP, "Configuration check failed!", nullptr);
        exception.printError();
      }
      if (!mShutdownRequested)
	      boost::this_thread::sleep(boost::posix_time::seconds(1));
    }
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Update producer and generation list. */

void Engine::updateProducerAndGenerationList() const
{
  FUNCTION_TRACE
  try
  {
    if (!mEnabled)
      return;

    ContentServer_sptr contentServer = getContentServer_sptr();

    if ((time(nullptr) - mProducerInfoList_updateTime) > 60)
    {
      mProducerInfoList_updateTime = time(nullptr);

      AutoWriteLock lock(&mProducerInfoList_modificationLock);

      mQueryServer->getProducerList(0, mProducerSearchList);

      // Producers defined in the content server
      ContentServer_sptr contentServer = getContentServer_sptr();
      contentServer->getProducerInfoList(0, mProducerInfoList);

      contentServer->getGenerationInfoList(0, mGenerationInfoList);
      mGenerationInfoList.sort(T::GenerationInfo::ComparisonMethod::generationId);

      contentServer->getGeometryInfoList(0, mGeometryInfoList);
      mGeometryInfoList.sort(T::GeometryInfo::ComparisonMethod::generationId);
    }

    if (mLevelInfoList.getLength() == 0 || (mLevelInfoList_lastUpdate + 300) < time(nullptr))
    {
      mLevelInfoList_lastUpdate = time(nullptr);

      T::LevelInfoList levelInfoList;

      if (contentServer->getLevelInfoList(0, levelInfoList) == 0)
      {
        AutoWriteLock lock(&mProducerInfoList_modificationLock);
        mLevelInfoList = levelInfoList;
      }
    }
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Get vertical grid. */

void Engine::getVerticalGrid(
    double lon1,
    double lat1,
    double lon2,
    double lat2,
    int steps,
    const std::string& utcTime,
    const std::string& valueProducerName,
    const std::string& valueParameter,
    const std::string& heightProducerName,
    const std::string& heightParameter,
    int geometryId,
    int /*forecastType*/,
    int /*forecastNumber*/,
    short areaInterpolationMethod,
    short timeInterpolationMethod,
    std::vector<T::Coordinate>& coordinates,
    std::vector<float>& gridData,
    uint& gridWidth,
    uint& gridHeight) const
{
  try
  {
    if (!mEnabled)
      return;

    ContentServer_sptr contentServer = getContentServer_sptr();
    DataServer_sptr dataServer = getDataServer_sptr();
    QueryServer_sptr queryServer = getQueryServer_sptr();

    std::set<double> levels1;
    std::set<double> levels2;

    T::SessionId sessionId = 0;
    T::GenerationInfoList gInfoList1;
    T::GenerationInfoList gInfoList2;

    int result = contentServer->getGenerationInfoListByProducerName(sessionId, valueProducerName, gInfoList1);
    if (result != 0)
    {
      Fmi::Exception exception(BCP, ContentServer::getResultString(result), nullptr);
      exception.addParameter("ProducerName", valueProducerName);
      throw exception;
    }

    result = contentServer->getGenerationInfoListByProducerName(sessionId, heightProducerName, gInfoList2);
    if (result != 0)
    {
      Fmi::Exception exception(BCP, ContentServer::getResultString(result));
      exception.addParameter("ProducerName", heightProducerName);
      throw exception;
    }

    T::GenerationInfo* gInfo1 = gInfoList1.getLastGenerationInfoByAnalysisTime();
    T::GenerationInfo* gInfo2 = gInfoList2.getLastGenerationInfoByAnalysisTime();

    if (gInfo1 != nullptr && gInfo2 != nullptr && gInfo1->mAnalysisTime != gInfo2->mAnalysisTime)
    {
      if (gInfo1->mAnalysisTime < gInfo2->mAnalysisTime)
        gInfo2 = gInfoList2.getGenerationInfoByAnalysisTime(gInfo1->mAnalysisTime);
      else if (gInfo1->mAnalysisTime > gInfo2->mAnalysisTime)
        gInfo1 = gInfoList1.getGenerationInfoByAnalysisTime(gInfo2->mAnalysisTime);
    }

    if (gInfo1 != nullptr && gInfo2 != nullptr && gInfo1->mAnalysisTime != gInfo2->mAnalysisTime)
    {
      Fmi::Exception exception(BCP, "Cannot find the same analysis time for values and heights!");
      throw exception;
    }

    getProducerParameterLevelList(valueProducerName, 3, 1, levels1);
    if (levels1.empty())
    {
      Fmi::Exception exception(BCP, "Cannot find valid levels for the value parameter!");
      exception.addParameter("ValueProducer", valueProducerName);
      throw exception;
    }

    getProducerParameterLevelList(heightProducerName, 3, 1, levels2);
    if (levels2.empty())
    {
      Fmi::Exception exception(BCP, "Cannot find valid levels for the height parameter!");
      exception.addParameter("HeightProducer", heightProducerName);
      throw exception;
    }

    if (levels1.size() != levels2.size())
    {
      Fmi::Exception exception(BCP, "The number of value parameter levels is different than the number "
          "of height parameter levels!");
      throw exception;
    }

    auto points = getIsocirclePoints(lon1, lat1, lon2, lat2, steps);

    for (auto level = levels1.rbegin(); level != levels1.rend(); ++level)
    {
      int lev = C_INT(*level);
      std::string levelSuffix = (geometryId > 0)
          ? (":" + std::to_string(geometryId) + ":3:" + std::to_string(lev))
          : ("::3:" + std::to_string(lev));

      std::string pa = valueParameter + ":" + valueProducerName + levelSuffix;

      std::vector < T::ParamValue > valueVec;
      std::vector < T::ParamValue > heightVec;

      int result1 = queryServer->getParameterValuesByPointListAndTime(sessionId, valueProducerName, pa, T::CoordinateTypeValue::LATLON_COORDINATES, points.first, utcTime,
          areaInterpolationMethod, timeInterpolationMethod, 1, valueVec);

      pa = heightParameter + ":" + heightProducerName + levelSuffix;
      int result2 = queryServer->getParameterValuesByPointListAndTime(sessionId, heightProducerName, pa, T::CoordinateTypeValue::LATLON_COORDINATES, points.first, utcTime,
          areaInterpolationMethod, timeInterpolationMethod, 1, heightVec);

      uint sz = points.first.size();
      if (result1 == 0 && result2 == 0 && valueVec.size() == sz && heightVec.size() == sz)
      {
        for (uint t = 0; t < sz; t++)
        {
          auto dist = points.second[t];
          coordinates.emplace_back(dist, heightVec[t]);

          gridData.emplace_back(valueVec[t]);
        }
      }
    }

    gridWidth = points.first.size();
    gridHeight = levels1.size();

#if 0
    int imageWidth = 1000; // points.first.size()*mp;
    int imageHeight = 1000;// len1*mp;
    bool rotate = true;
    double mpy = (double)imageHeight / maxHeight;
    double mpx = (double)imageWidth / maxDistance;

    std::vector<float> contourLowValues;
    std::vector<float> contourHighValues;
    T::ByteData_vec contours;

    float m = minValue;
    uint ss = C_UINT((maxValue - minValue) / 2) + 1;
    for (uint t=0; t<ss; t++)
    {
      if (t == 0)
      contourLowValues.emplace_back(100.0);
      else
      contourLowValues.emplace_back(m);

      m = m + 2;
      contourHighValues.emplace_back(m);
    }

    getIsobands(gridData,&coordinates,points.first.size(),levels1.size(),contourLowValues,contourHighValues,T::AreaInterpolationMethod::Linear,0,1,contours);

    ImagePaint imagePaint(imageWidth,imageHeight,0xFFFFFFFF,false,rotate);

    int sz = imageWidth * imageHeight;
    unsigned long *image = new unsigned long[sz];
    for (int t=0; t<sz; t++)
    image[t] = 0xFF0000;

    // ### Painting contours into the image:

    if (contours.size() > 0)
    {
      uint c = 250;
      uint step = 250 / contours.size();

      uint t = 0;
      for (auto it = contours.begin(); it != contours.end(); ++it)
      {
        uint col = (c << 16) + (c << 8) + c;

        imagePaint.paintWkb(mpx,mpy,0,0,*it,col);
        c = c - step;
        t++;
      }
    }

    T::ByteData_vec contours2;
    getIsolines(gridData,&coordinates,points.first.size(),levels1.size(),contourLowValues,T::AreaInterpolationMethod::Linear,0,1,contours2);
    for (auto it = contours2.begin(); it != contours2.end(); ++it)
    {
      imagePaint.paintWkb(mpx,mpy,0,0,*it,0x000000);
    }

    imagePaint.savePngImage("/tmp/test.png");
#endif
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}

/*! \brief Engine: Set dem. */

void Engine::setDem(const std::shared_ptr<Fmi::DEM>& dem)
{
  try
  {
    if (!mEnabled)
      return;

    mDem = dem;
    mQueryServer->setDem(dem);
    mDataServer->setDem(dem);
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}


/*! \brief Engine: Set land cover. */

void Engine::setLandCover(const std::shared_ptr<Fmi::LandCover>& landCover)
{
  try
  {
    if (!mEnabled)
      return;

    mLandCover = landCover;
    mQueryServer->setLandCover(landCover);
    mDataServer->setLandCover(landCover);
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    throw exception;
  }
}

/*! \brief Engine: Start update processing. */

void Engine::startUpdateProcessing()
{
  try
  {
    if (!mEnabled)
      return;

    pthread_create(&mThread, nullptr, gridEngine_updateThread, this);
  }
  catch (...)
  {
    Fmi::Exception exception(BCP, "Operation failed!", nullptr);
    exception.addParameter("Configuration file", mConfigurationFile_name);
    throw exception;
  }
}


/*! \brief Engine: Request grid generation info. */

ContentTable  Engine::requestGridGenerationInfo(const Spine::HTTP::Request &theRequest) const
try
{
  auto producer = theRequest.getParameter("producer");
  std::string timeFormat = Spine::optional_string(theRequest.getParameter("timeformat"), "sql");
  auto producerInfo = getGenerationInfo(producer, timeFormat);
  return producerInfo;
}
catch (...)
{
  throw Fmi::Exception(BCP, "Operation failed!");
}


/*! \brief Engine: Request grid qd generation info. */

ContentTable  Engine::requestGridQdGenerationInfo(const Spine::HTTP::Request &theRequest) const
try
{
  auto producer = theRequest.getParameter("producer");
  std::string timeFormat = Spine::optional_string(theRequest.getParameter("timeformat"), "sql");
  auto producerInfo = getExtGenerationInfo(producer, timeFormat);
  return producerInfo;
}
catch (...)
{
  throw Fmi::Exception(BCP, "Operation failed!");
}


/*! \brief Engine: Request grid parameter info. */

ContentTable  Engine::requestGridParameterInfo(const Spine::HTTP::Request &theRequest) const
try
{
  auto producer = theRequest.getParameter("producer");
  auto producerInfo = getParameterInfo(producer);
  return producerInfo;
}
catch (...)
{
  throw Fmi::Exception(BCP, "Operation failed!");
}


/*! \brief Engine: The lines of the automatically updated mapping files (mappingUpdateFile).

    The files are written on the server's local disk when the content has parameters the
    configured mapping files do not map. Configuration tools read them from here to merge the
    new mappings into the configuration. Optional parameter: type=fmi|newbase|netCdf.
*/

ContentTable Engine::requestGridMappingUpdates(const Spine::HTTP::Request &theRequest) const
try
{
  auto type = theRequest.getParameter("type");

  Spine::TableFormatter::Names headers{"#", "Type", "File", "Line"};
  std::unique_ptr<Spine::Table> resultTable(new Spine::Table);
  resultTable->setNames(headers);
  resultTable->setTitle("Parameter mapping updates");

  const std::pair<const char*, const std::string*> files[] = {
      {"fmi", &mParameterMappingDefinitions_autoFile_fmi},
      {"newbase", &mParameterMappingDefinitions_autoFile_newbase},
      {"netCdf", &mParameterMappingDefinitions_autoFile_netCdf}};

  uint row = 0;
  for (const auto& f : files)
  {
    if (f.second->empty() || (type && strcasecmp(type->c_str(), f.first) != 0))
      continue;

    std::ifstream in(*f.second);
    std::string line;
    while (std::getline(in, line))
    {
      if (line.empty() || line[0] == '#')
        continue;
      resultTable->set(0, row, std::to_string(row + 1));
      resultTable->set(1, row, f.first);
      resultTable->set(2, row, *f.second);
      resultTable->set(3, row, line);
      row++;
    }
  }
  return resultTable;
}
catch (...)
{
  throw Fmi::Exception(BCP, "Operation failed!");
}


/*! \brief Engine: Request grid producer info. */

ContentTable  Engine::requestGridProducerInfo(const Spine::HTTP::Request &theRequest) const
try
{
  auto producer = theRequest.getParameter("producer");
  std::string timeFormat = Spine::optional_string(theRequest.getParameter("timeformat"), "sql");
  auto producerInfo = getProducerInfo(producer, timeFormat);
  return producerInfo;
}
catch (...)
{
  throw Fmi::Exception(BCP, "Operation failed!");
}


}  // namespace Grid
}  // namespace Engine
}  // namespace SmartMet

// DYNAMIC MODULE CREATION TOOLS

extern "C" void* engine_class_creator(const char* configfile, void* /* user_data */)
{
  return new SmartMet::Engine::Grid::Engine(configfile);
}

extern "C" const char* engine_name()
{
  return "grid";
}
