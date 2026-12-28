#include "Browser.h"
#include <grid-files/grid/GridFile.h>
#include <macgyver/Hash.h>
#include <spine/Convenience.h>
#include <grid-content/contentServer/definition/ContentInfoList.h>
#include <grid-content/contentServer/definition/FileInfoList.h>
#include <grid-content/contentServer/definition/GenerationInfoList.h>
#include <grid-content/contentServer/definition/ProducerInfoList.h>
#include <grid-content/dataServer/definition/ServiceInterface.h>
#include <grid-content/queryServer/definition/ServiceInterface.h>
#include <grid-content/sessionManagement/definition/SessionInfo.h>
#include <grid-content/userManagement/definition/UserInfo.h>
#include <grid-files/common/AttributeNode.h>
#include <grid-files/common/GeneralFunctions.h>
#include <grid-files/common/Log.h>
#include <macgyver/Exception.h>
#include <spine/HTTP.h>
#include <fstream>
#include <mutex>
#include <ctime>
#include <optional>
#include <sstream>
#include "Engine.h"


namespace SmartMet
{

namespace Engine
{
namespace Grid
{


#define MODE_NONE              0
#define MODE_ADD_REQUEST       1
#define MODE_EDIT_REQUEST      2
#define MODE_DELETE_REQUEST    3
#define MODE_GENERATE_REQUEST  4

#define MODE_LOG_ENABLE        10
#define MODE_LOG_DISABLE       11
#define MODE_LOG_CLEAR         12

#define MODE_ADD_CONFIRM       101
#define MODE_EDIT_CONFIRM      102
#define MODE_DELETE_CONFIRM    103
#define MODE_GENERATE_CONFIRM  104


// ----------------------------------------------------------------------
/*! \brief HTML-escape a request- or data-derived string.
 *
 * Every value that originates from the HTTP request, the session, the content
 * database or configuration/log files must be escaped before it is written into
 * the generated HTML in order to prevent stored/reflected cross-site scripting
 * (XSS). Escaping the characters & < > " ' neutralizes any HTML/script markup.
 */
// ----------------------------------------------------------------------

namespace
{
// The browser pages are requested by several threads at the same time. There is only one
// browser in a process, and the mutexes are here in order to keep the class as it is.
std::mutex browserCacheMutex;      // content list cache
std::mutex browserFilenamesMutex;  // mFilenames

std::string esc(const std::string& theValue)
{
  return Spine::htmlescape(theValue);
}

std::string esc(const char *theValue)
{
  if (theValue == nullptr)
    return {};
  return Spine::htmlescape(theValue);
}



/*! \brief Writes the table cell of field number f (1..) of a parameter mapping file record. */

void writeMappingField(std::ostringstream& output,uint f,const std::string& field)
{
  const char* paramIdType[] = {"UNKNOWN","FMI-ID","FMI-NAME","GRIB-ID","NEWBASE-ID","NEWBASE-NAME"};
  const char* levelIdType[] = {"UNKNOWN","FMI","GRIB1","GRIB2"};
  const char* interpolationMethod[] = {"None","Linear","Nearest","Min","Max","Logarithmic"};

  uint i = toUInt32(field.c_str());
  switch (f)
  {
    case 3:
      if (i < 6)
        output << "<TD>" << paramIdType[i] << "</TD>";
      else
        output << "<TD>" << esc(field) << "</TD>";
      break;

    case 6:
      if (i < 4)
        output << "<TD>" << levelIdType[i] << "</TD>";
      else
        output << "<TD>" << esc(field) << "</TD>";
      break;

    case 9:
    case 10:
      if (i < 5)
        output << "<TD>" << interpolationMethod[i] << "</TD>";
      else
        output << "<TD>" << esc(field) << "</TD>";
      break;

    case 11:
      if (i < 6)
        output << "<TD>" << interpolationMethod[i] << "</TD>";
      else
        output << "<TD>" << esc(field) << "</TD>";
      break;

    default:
      output << "<TD>" << esc(field) << "</TD>";
      break;
  }
}


/*! \brief Writes the previous and next page links of a table paged by the start index parameter indexName. */

void writeIndexPageLinks(std::ostringstream& output,const char *indexName,uint startIndex,uint maxRecords,uint len)
{
  std::string bg = "#C0C0C0";
  std::string p1 = R"(<TD width="70" align="center" style="background:)" + bg + ";\" onmouseout=\"this.style='background:" + bg + R"(;'" onmouseover="this.style='background:#0000FF; color:#FFFFFF;';" onClick="getPage(this,parent,'/grid-admin?)";
  std::string p2 = R"(<TD width="70" style="background:)" + bg + ";\" >&nbsp;</TD>\n";

  output << "<HR>\n";
  output << "<TABLE style=\"font-size:12;\"><TR>\n";

  if (startIndex > 0)
  {
    if (startIndex > maxRecords)
      output << p1 << indexName << "=" << (startIndex-maxRecords) << "');\" >&lt;&lt;</TD>\n";
    else
      output << p1 << indexName << "=0');\" >&lt;&lt;</TD>\n";
  }
  else
    output << p2;

  if (len > (startIndex+maxRecords))
    output << p1 << indexName << "=" << (startIndex+maxRecords) << "');\" >&gt;&gt;</TD>\n";
  else
    output << p2;

  output << "</TR></TABLE>\n";
}

/*! \brief Writes the table cells of a generation. */

void writeGenerationCells(std::ostringstream& output,const T::GenerationInfo& generation,bool mainSource)
{
  const char *statusStr[] = {"Unknown","Ready","Not Ready"};

  output << "<TD>"<< generation.mGenerationId << "</TD>";
  if (!mainSource)
  {
    output << "<TD>"<< ((generation.mGenerationId % 0xFF00000000L) >> 32) << "</TD>";
    output << "<TD>"<< (generation.mGenerationId & 0xFFFFFFFF) << "</TD>";
  }
  output << "<TD>"<< esc(generation.mName) << "</TD>";
  output << "<TD>"<< esc(generation.mDescription) << "</TD>";
  output << "<TD>"<< esc(generation.mAnalysisTime) << "</TD>";
  output << "<TD>"<< generation.mFlags << "</TD>";
  output << "<TD>"<< generation.mSourceId << "</TD>";
  output << "<TD>"<< statusStr[(int)generation.mStatus % 3] << "</TD>";
  if (generation.mModificationTime > 0)
    output << "<TD>"<< utcTimeFromTimeT(generation.mModificationTime) << "</TD>";
  else
    output << "<TD></TD>";

  if (generation.mDeletionTime > 0)
    output << "<TD>"<< utcTimeFromTimeT(generation.mDeletionTime) << "</TD>";
  else
    output << "<TD></TD>";
}

/*! \brief Writes the previous and next page links of the file table. */

void writeFilePageLinks(std::ostringstream& output,T::FileId startFileId,T::FileId nextFileId,uint len,uint maxRecords)
{
  std::string bg = "#C0C0C0";
  std::string p1 = R"(<TD width="70" align="center" style="background:)" + bg + ";\" onmouseout=\"this.style='background:" + bg + R"(;'" onmouseover="this.style='background:#0000FF; color:#FFFFFF;';" onClick="getPage(this,parent,'/grid-admin?)";
  std::string p2 = R"(<TD width="70" style="background:)" + bg + ";\" >&nbsp;</TD>\n";

  output << "<HR>\n";
  output << "<TABLE style=\"font-size:12;\"><TR>\n";

  if (startFileId > 0)
    output << p1 << "endFileId=" << (startFileId-1) << "');\" >&lt;&lt;</TD>\n";
  else
    output << p2;

  if (len >= maxRecords)
    output << p1 << "startFileId=" << nextFileId << "&endFileId=0');\" >&gt;&gt;</TD>\n";
  else
    output << p2;

  output << "</TR></TABLE>\n";
}

/*! \brief Writes the table cells of a content. */

void writeContentCells(std::ostringstream& output,const T::ContentInfo& content)
{
  output << "<TD>"<< content.mMessageIndex << "</TD>";
  output << "<TD>"<< content.mFilePosition << "</TD>";
  output << "<TD>"<< content.mMessageSize << "</TD>";
  output << "<TD>"<< esc(content.getForecastTime()) << "</TD>";
  output << "<TD>"<< content.mFmiParameterId << "</TD>";
  output << "<TD>"<< esc(content.getFmiParameterName()) << "</TD>";
  output << "<TD>"<< (int)content.mFmiParameterLevelId << "</TD>";
  output << "<TD>"<< content.mParameterLevel << "</TD>";
  output << "<TD>"<< content.mForecastType << "</TD>";
  output << "<TD>"<< content.mForecastNumber << "</TD>";
  output << "<TD>"<< content.mGeometryId << "</TD>";
  output << "<TD>"<< content.mAggregationId << "</TD>";
  output << "<TD>"<< content.mAggregationPeriod << "</TD>";
  output << "<TD>"<< content.mProcessingTypeId << "</TD>";
  output << "<TD>"<< content.mProcessingTypeValue1 << "</TD>";
  output << "<TD>"<< content.mProcessingTypeValue2 << "</TD>";
  output << "<TD>"<< content.mFlags << "</TD>";
  output << "<TD>"<< content.mSourceId << "</TD>";
  if (content.mModificationTime > 0)
    output << "<TD>"<< utcTimeFromTimeT(content.mModificationTime) << "</TD>";
  else
    output << "<TD></TD>";

  if (content.mDeletionTime > 0)
    output << "<TD>"<< utcTimeFromTimeT(content.mDeletionTime) << "</TD>";
  else
    output << "<TD></TD>";

}



/*! \brief Writes the content editor form. */

void writeContentForm(std::ostringstream& output,const T::ContentInfo& cInfo)
{
  std::string ft = utcTimeFromTimeT(cInfo.mForecastTimeUTC);

  std::string dt = "21000101T000000";
  if (cInfo.mDeletionTime > 0)
    dt = utcTimeFromTimeT(cInfo.mDeletionTime);

  std::string mt = utcTimeFromTimeT(cInfo.mModificationTime);
  std::string p1 = R"(<TR><TD width="240" bgColor="#D0D0D0">)";
  std::string p2 = R"(</TD><TD><INPUT style="width:100%;" type="text" )";
  std::string p3 = "\"></TD></TR>";

  output << "<HR>\n";
  output << "<H2>Content</H2>\n";
  output << "<TABLE border=\"1\" width=\"100%\" style=\"font-size:12;\">\n";
  output << p1 << "FileId</TD><TD>"<< cInfo.mFileId << "</TD></TR>";
  output << p1 << "MessageIndex</TD><TD>"<< cInfo.mMessageIndex << "</TD></TR>";
  output << p1 << "FilePosition" << p2 << R"(id="content_filePosition" value=")" << cInfo.mFilePosition << p3;
  output << p1 << "MessageSize" << p2 << R"(id="content_messageSize" value=")" << cInfo.mMessageSize << p3;
  output << p1 << "ForecastTime" << p2 << R"(id="content_forecastTime" value=")" << ft << p3;
  output << p1 << "FmiParameterId" << p2 << R"(id="content_fmiParameterId" value=")" << cInfo.mFmiParameterId << p3;
  output << p1 << "FmiParameterName" << p2 << R"(id="content_fmiParameterName" value=")" << esc(cInfo.getFmiParameterName()) << p3;
  output << p1 << "FmiParameterLevelId" << p2 << R"(id="content_fmiParameterLevelId" value=")" << cInfo.mFmiParameterLevelId << p3;
  output << p1 << "ParameterLevel" << p2 << R"(id="content_parameterLevel" value=")" << cInfo.mParameterLevel << p3;
  output << p1 << "ForecastType" << p2 << R"(id="content_forecastType" value=")" << cInfo.mForecastType << p3;
  output << p1 << "ForecastNumber" << p2 << R"(id="content_forecastNumber" value=")" << cInfo.mForecastNumber << p3;
  output << p1 << "GeometryId" << p2 << R"(id="content_geometryId" value=")" << cInfo.mGeometryId << p3;
  output << p1 << "AggregationId" << p2 << R"(id="content_aggregationId" value=")" << cInfo.mAggregationId << p3;
  output << p1 << "AggregationPeriod" << p2 << R"(id="content_aggregationPeriod" value=")" << cInfo.mAggregationPeriod << p3;
  output << p1 << "ProcessingTypeId" << p2 << R"(id="content_processingTypeId" value=")" << cInfo.mProcessingTypeId << p3;
  output << p1 << "ProcessingTypeValue1" << p2 << R"(id="content_processingTypeValue1" value=")" << cInfo.mProcessingTypeValue1 << p3;
  output << p1 << "ProcessingTypeValue2" << p2 << R"(id="content_processingTypeValue2" value=")" << cInfo.mProcessingTypeValue2 << p3;
  output << p1 << "Flags" << p2 << R"(id="content_flags" value=")" << cInfo.mFlags << p3;
  output << p1 << "SourceId" << p2 << R"(id="content_sourceId" value=")" << cInfo.mSourceId << p3;
  output << p1 << "ModificationTime" << p2 << R"(id="content_modificationTime" value=")" << mt << p3;
  output << p1 << "DeletionTime" << p2 << R"(id="content_deletionTime" value=")" << dt << p3;
  output << "</TABLE>\n";
}



/*! \brief Writes the links which jump the given number of messages backward or forward. */

void writeMessageJumpLinks(std::ostringstream& output,const std::string& p1,const std::string& p2,uint startMessageIndex,uint len,uint maxRecords,uint step,const char *backward,const char *forward)
{
  output << "<TD width=\"50\"> </TD>\n";

  if (startMessageIndex > 0)
  {
    if (startMessageIndex >= step)
      output << p1 << (startMessageIndex-step) << "');\" >" << backward << "</TD>\n";
    else
      output << p1 << "0');\" >" << backward << "</TD>\n";
  }
  else
    output << p2;

  if ((startMessageIndex+maxRecords) < len)
  {
    if ((startMessageIndex+step) < len)
      output << p1 << (startMessageIndex+step) << "');\" >" << forward << "</TD>\n";
    else
      output << p1 << (len-maxRecords) << "');\" >" << forward << "</TD>\n";
  }
  else
    output << p2;
}



/*! \brief Writes the page links of the content table. */

void writeMessagePageLinks(std::ostringstream& output,uint startMessageIndex,uint nextMessageIndex,uint len,uint maxRecords)
{
  std::string bg = "#C0C0C0";
  std::string p1 = R"(<TD width="70" align="center" style="background:)" + bg + ";\" onmouseout=\"this.style='background:" + bg + R"(;'" onmouseover="this.style='background:#0000FF; color:#FFFFFF;';" onClick="getPage(this,parent,'/grid-admin?startMessageIndex=)";
  std::string p2 = R"(<TD width="70" style="background:)" + bg + ";\" >&nbsp;</TD>\n";

  output << "<HR>\n";
  output << "<TABLE style=\"font-size:12;\"><TR>\n";

  if (startMessageIndex >= maxRecords)
    output << p1 << (startMessageIndex-maxRecords) << "');\" >&lt;&lt;</TD>\n";
  else if (startMessageIndex > 0)
    output << p1 << "0" << "');\" >&lt;&lt;</TD>\n";
  else
    output << p2;

  if ((startMessageIndex+maxRecords) < len)
    output << p1 << nextMessageIndex << "');\" >&gt;&gt;</TD>\n";
  else
    output << p2;

  if (len > 100)
  {
    writeMessageJumpLinks(output,p1,p2,startMessageIndex,len,maxRecords,100,"&lt;&lt;&lt;","&gt;&gt;&gt;");
  }

  if (len > 1000)
  {
    writeMessageJumpLinks(output,p1,p2,startMessageIndex,len,maxRecords,1000,"&lt;&lt;&lt;&lt;","&gt;&gt;&gt;&gt;");
  }

  if (len > 10000)
  {
    writeMessageJumpLinks(output,p1,p2,startMessageIndex,len,maxRecords,10000,"&lt;&lt;&lt;&lt;&lt;","&gt;&gt;&gt;&gt;&gt;");
  }

  for (uint t=len; t<maxRecords; t++)
  {
    output << "<TR><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD></TR>\n";
  }
  output << "</TR></TABLE>\n";
}
}  // anonymous namespace


/*! \brief Engine: Constructor. */

Browser::Browser()
{
  try
  {
    mFlags = 0;
    mCachedContentCount = 0;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}





/*! \brief Engine: Destructor. */

Browser::~Browser() = default;





/*! \brief Engine: Init. */

void Browser::init(const char *theConfigurationFile,Engine *theGridEngine)
{
  try
  {
    mConfigurationFile.readFile(theConfigurationFile);
    mGridEngine = theGridEngine;
    mCacheContentServer = mGridEngine->getContentServer_sptr();
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}





/*! \brief Engine: Set flags. */

void Browser::setFlags(UInt64 flags)
{
  try
  {
    mFlags = flags;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}





/*! \brief Engine: Get flags. */

UInt64 Browser::getFlags() const
{
  try
  {
    return mFlags;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}





/*! \brief Engine: Include file. */

bool Browser::includeFile(std::ostringstream& output,const char *filename)
{
  try
  {
    std::ifstream file(filename);
    if (!file)
      return false;

    // The file is shown as text inside a PRE element
    std::ostringstream content;
    content << file.rdbuf();
    output << esc(content.str());
    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Update session parameters. */

void Browser::updateSessionParameters(SessionManagement::SessionInfo& session,const Spine::HTTP::Request& theRequest,Spine::HTTP::Response& /*theResponse*/)
{
  try
  {
    auto v = theRequest.getParameter("producerId");
    if (v)
      session.setAttribute("grid-engine","producerId",v->c_str());

    v = theRequest.getParameter("producerName");
    if (v)
      session.setAttribute("grid-engine","producerName",v->c_str());

    v = theRequest.getParameter("startProducerIndex");
    if (v)
      session.setAttribute("grid-engine","startProducerIndex",v->c_str());

    v = theRequest.getParameter("generationId");
    if (v)
      session.setAttribute("grid-engine","generationId",v->c_str());

    v = theRequest.getParameter("generationName");
    if (v)
      session.setAttribute("grid-engine","generationName",v->c_str());

    v = theRequest.getParameter("startGenerationIndex");
    if (v)
      session.setAttribute("grid-engine","startGenerationIndex",v->c_str());

    v = theRequest.getParameter("fileId");
    if (v)
      session.setAttribute("grid-engine","fileId",v->c_str());

    v = theRequest.getParameter("startFileId");
    if (v)
      session.setAttribute("grid-engine","startFileId",v->c_str());

    v = theRequest.getParameter("endFileId");
    if (v)
      session.setAttribute("grid-engine","endFileId",v->c_str());

    v = theRequest.getParameter("startMessageIndex");
    if (v)
      session.setAttribute("grid-engine","startMessageIndex",v->c_str());

    v = theRequest.getParameter("messageIndex");
    if (v)
      session.setAttribute("grid-engine","messageIndex",v->c_str());

    v = theRequest.getParameter("source");
    if (v)
      session.setAttribute("grid-engine","source",v->c_str());

    v = theRequest.getParameter("sourceIdx");
    if (v)
      session.setAttribute("grid-engine","sourceIdx",v->c_str());

    //session.print(std::cout,0,0);
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Reads the content information from the request parameters. */

void Browser::readContentParameters(const Spine::HTTP::Request& theRequest,T::ContentInfo& cInfo,uint& mode)
{
  try
  {
    auto v = theRequest.getParameter("filePosition");
    if (v)
      cInfo.mFilePosition = toInt64(v->c_str());

    v = theRequest.getParameter("messageSize");
    if (v)
      cInfo.mMessageSize = toInt32(v->c_str());

    v = theRequest.getParameter("fmiParameterName");
    if (v)
      cInfo.setFmiParameterName(v->c_str());

    v = theRequest.getParameter("fmiParameterId");
    if (v)
      cInfo.mFmiParameterId = toInt32(v->c_str());

    v = theRequest.getParameter("fmiParameterLevelId");
    if (v)
      cInfo.mFmiParameterLevelId = toInt32(v->c_str());

    v = theRequest.getParameter("parameterLevel");
    if (v)
      cInfo.mParameterLevel = toInt32(v->c_str());

    v = theRequest.getParameter("forecastType");
    if (v)
      cInfo.mForecastType = toInt32(v->c_str());

    v = theRequest.getParameter("forecastNumber");
    if (v)
      cInfo.mForecastNumber = toInt32(v->c_str());

    v = theRequest.getParameter("geometryId");
    if (v)
      cInfo.mGeometryId = toInt32(v->c_str());


    v = theRequest.getParameter("aggregationId");
    if (v)
      cInfo.mAggregationId = toInt32(v->c_str());

    v = theRequest.getParameter("aggregationPeriod");
    if (v)
      cInfo.mAggregationPeriod = toInt32(v->c_str());

    v = theRequest.getParameter("processingTypeId");
    if (v)
      cInfo.mProcessingTypeId = toInt32(v->c_str());

    v = theRequest.getParameter("processingTypeValue1");
    if (v)
      cInfo.mProcessingTypeValue1 = toDouble(v->c_str());

    v = theRequest.getParameter("processingTypeValue2");
    if (v)
      cInfo.mProcessingTypeValue2 = toDouble(v->c_str());

    v = theRequest.getParameter("flags");
    if (v)
      cInfo.mFlags = toInt32(v->c_str());

    v = theRequest.getParameter("sourceId");
    if (v)
      cInfo.mSourceId = toInt32(v->c_str());

    readContentTimes(theRequest,cInfo,mode);
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Reads the content times from the request parameters. The mode is cleared for invalid times. */

void Browser::readContentTimes(const Spine::HTTP::Request& theRequest,T::ContentInfo& cInfo,uint& mode)
{
  try
  {
    auto v = theRequest.getParameter("forecastTime");
    if (v)
    {
      try
      {
        cInfo.setForecastTime(*v);
      }
      catch (...)
      {
        mode = 0;
      }
    }

    v = theRequest.getParameter("deletionTime");
    if (v)
    {
      try
      {
        cInfo.mDeletionTime = utcTimeToTimeT(*v);
      }
      catch (...)
      {
        mode = 0;
      }
    }

    v = theRequest.getParameter("modificationTime");
    if (v)
    {
      try
      {
        cInfo.mModificationTime = utcTimeToTimeT(*v);
      }
      catch (...)
      {
        mode = 0;
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Removes the file from the content list cache. */

void Browser::invalidateCachedFile(T::FileId fileId)
{
  std::lock_guard<std::mutex> lock(browserCacheMutex);
  for (std::size_t t=0; t<CONTENT_CACHE_SIZE; t++)
  {
    if (mCachedFileId[t] == fileId)
      mCachedFileId[t] = 0;
  }
}



/*! \brief Engine: Adds, updates or deletes a content according to the mode. */

void Browser::modifyContent(SessionManagement::SessionInfo& session,const Spine::HTTP::Request& theRequest,ContentServer::ServiceInterface& contentServer,uint mode,T::ContentInfo& cInfo,T::FileId fileId,T::MessageIndex& messageIndex)
{
  try
  {
    readContentParameters(theRequest,cInfo,mode);

    switch (mode)
    {
      case MODE_ADD_CONFIRM:
      {
        int res = contentServer.addContentInfo(0,cInfo);
        if (res != 0)
        {
          // Content addition failed
        }
        else
        {
          invalidateCachedFile(fileId);
        }
      }
      break;

      case MODE_EDIT_CONFIRM:
      {
        int res = contentServer.setContentInfo(0,cInfo);
        if (res != 0)
        {
          // Content modification failed
        }
        else
        {
          invalidateCachedFile(fileId);
        }
      }
      break;

      case MODE_DELETE_CONFIRM:
      {
        int res = contentServer.deleteContentInfo(0,fileId,messageIndex);
        if (res != 0)
        {
          // Content deletion failed
        }
        else
        {
          {
            std::lock_guard<std::mutex> lock(browserCacheMutex);
            for (std::size_t t=0; t<CONTENT_CACHE_SIZE; t++)
            {
              if (mCachedFileId[t] == fileId)
              {
                mCachedContentInfoList[t].deleteContentInfoByFileIdAndMessageIndex(fileId,messageIndex);
                break;
              }
            }
          }
          messageIndex = 0xFFFFFFFF;
          session.setAttribute("grid-engine","messageIndex",messageIndex);
        }
      }
      break;
      default:
        break;
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Gets the content list of the file (from the cache, when available). */

T::ContentInfoList* Browser::getContentList(ContentServer::ServiceInterface& contentServer,T::FileId fileId,T::ContentInfoList& contentInfoList)
{
  try
  {
    // The cache is shared by all the requests, and another request may replace or modify
    // any of its lists at any time. The caller hence always gets a copy of its own.

    {
      std::lock_guard<std::mutex> lock(browserCacheMutex);
      for (std::size_t t=0; t<CONTENT_CACHE_SIZE; t++)
      {
        if (mCachedFileId[t] == fileId)
        {
          if (mCachedContentInfoList[t].getLength() > 0)
          {
            contentInfoList = mCachedContentInfoList[t];
            return &contentInfoList;
          }
          break;
        }
      }
    }

    contentServer.getContentListByFileId(0,fileId,contentInfoList);
    if (contentInfoList.getLength() > 1000)
    {
      std::lock_guard<std::mutex> lock(browserCacheMutex);
      uint idx = mCachedContentCount % CONTENT_CACHE_SIZE;
      mCachedContentInfoList[idx] = contentInfoList;
      mCachedFileId[idx] = fileId;
      mCachedContentCount++;
    }

    return &contentInfoList;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Writes the content table rows. The selected content is copied to cInfo. */

void Browser::writeContentRows(std::ostringstream& output,T::ContentInfoList& cList,uint maxRecords,T::MessageIndex startMessageIndex,T::MessageIndex messageIndex,T::ContentInfo& cInfo,uint& nextMessageIndex)
{
  try
  {
    uint cnt = 0;
    for (uint t=0; t<maxRecords; t++)
    {
      T::ContentInfo *content = cList.getContentInfoByIndex(startMessageIndex+t);

      if (content != nullptr)
      {
        cnt++;
        std::string fg = "#000000";
        std::string bg = "#FFFFFF";

        if (content->mDeletionTime > 0 && content->mDeletionTime < (time(nullptr) + 120))
          fg = "#808080";

        nextMessageIndex = content->mMessageIndex+1;
        if (content->mMessageIndex == messageIndex)
        {
          if (content->mDeletionTime == 0 || content->mDeletionTime > (time(nullptr) + 120))
          {
            cInfo = *content;
            fg = "#FFFFFF";
            bg = "#FF0000";

#if 0
            std::ostringstream url;

            url << "/grid-gui";
            url << "?session=";
            url << "bg=light";
            url << ";bl=1";
            url << ";cl=Grey";
            url << ";cm=None";
            url << ";f=" << content->mFileId;
            url << ";fn=" << content->mForecastNumber;
            url << ";ft=" << content->mForecastType;
            url << ";g=" << content->mGenerationId;
            url << ";gm=" << content->mGeometryId;
            url << ";hu=128";
            url << ";is=DarkGrey";
            url << ";iv=Generated";
            url << ";k=";
            url << ";l=" << content->mParameterLevel;
            url << ";lb=Grey";
            url << ";lm=LightGrey";
            url << ";lo=None";
            url << ";lt=" << toString(content->mFmiParameterLevelId);
            url << ";m=" << content->mMessageIndex;
            url << ";max=16";
            url << ";mi=Default";
            url << ";min=6";
            url << ";p=" << content->getFmiParameterName();
            url << ";pg=main";
            url << ";pi=" << content->mProducerId;
            url << ";pn=" << producerName;
            url << ";pre=Image";
            url << ";pro=" << content->mGeometryId;
            url << ";sa=60";
            url << ";sm=LightCyan";
            url << ";st=10";
            url << ";sy=None";
            url << ";t=" << content->getForecastTime();
            url << ";tg=";
            url << ";tgt=Month";
            url << ";u=";
            url << ";xx=";
            url << ";yy=";

            output << "<TR style=\"background:" << bg <<"; color:" << fg << ";\" onClick=\"window.open('" << url.str() << "','_blank');\" >\n";
#endif
            output << "<TR style=\"background:" << bg <<"; color:" << fg << ";\" >\n";
          }
          else
          {
            bg = "#E0E0E0";
            output << "<TR style=\"background:" << bg <<"; color:" << fg << ";\" >\n";
          }
        }
        else
        {
          output << "<TR style=\"background:" << bg <<"; color:" << fg << ";\" onmouseout=\"this.style='background:" << bg <<"; color:" << fg << R"(;'" onmouseover="this.style='background:#FFFF00; color:#000000;';" onClick="getPage(this,parent,'/grid-admin?messageIndex=)" << content->mMessageIndex << "&startMessageIndex=" << startMessageIndex <<"');\" >\n";
        }

        writeContentCells(output,*content);

        output << "</TR>";
      }
    }

    for (uint t=cnt; t<maxRecords; t++)
    {
      output << "<TR><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD></TD><TD>&nbsp;</TD></TD><TD>&nbsp;</TD></TD><TD>&nbsp;</TD></TD><TD>&nbsp;</TD></TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD></TR>\n";
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Writes the content editor and the content modification buttons. */

void Browser::writeContentEditor(std::ostringstream& output,uint mode,const T::ContentInfo& cInfo,T::FileId fileId,T::MessageIndex messageIndex,T::MessageIndex startMessageIndex)
{
  try
  {
    std::string prod = "&startMessageIndex=" + toString(startMessageIndex);

    if (mode > 0  && mode < 100)
      writeContentForm(output,cInfo);

    std::string bg = "#C0C0C0";
    std::string p1 = R"(<TD width="150" height="25" align="center" style="background:)" + bg + ";\" onmouseout=\"this.style='background:" + bg + R"(;'" onmouseover="this.style='background:#0000FF; color:#FFFFFF';" onClick="getPage(this,parent,'/grid-admin?mode=)";

    output << "<HR>\n";
    output << "<TABLE style=\"font-size:12;\">\n";
    output << "<TR>\n";

    switch (mode)
    {
      case MODE_NONE:
        output << p1 << MODE_ADD_REQUEST << prod << "&messageIndex=" << messageIndex << "');\" >New content</TD>\n";
        if (fileId !=0  &&  messageIndex != 0xFFFFFFFF)
        {
          output << p1 << MODE_EDIT_REQUEST << prod << "&messageIndex=" << messageIndex << "');\" >Edit content</TD>\n";
          output << p1 << MODE_DELETE_REQUEST << prod << "&messageIndex=" << messageIndex << "');\" >Delete content</TD>\n";
        }
        break;

      case MODE_ADD_REQUEST:
        output << p1 << MODE_ADD_CONFIRM << prod << "&messageIndex=" << messageIndex << "&fmiParameterName='+content_fmiParameterName.value+'&fmiParameterId='+content_fmiParameterId.value+'&fmiParameterLevelId='+content_fmiParameterLevelId.value+'&parameterLevel='+content_parameterLevel.value+'&flags='+content_flags.value+'&sourceId='+content_sourceId.value+'&forecastType='+content_forecastType.value+'&forecastNumber='+content_forecastNumber.value+'&geometryId='+content_geometryId.value+'&aggregationId='+content_aggregationId.value+'&aggregationPeriod='+content_aggregationPeriod.value+'&processingTypeId='+content_processingTypeId.value+'&processingTypeValue1='+content_processingTypeValue1.value+'&processingTypeValue2='+content_processingTypeValue2.value+'&modificationTime='+content_modificationTime.value+'&deletionTime='+content_deletionTime.value+'&forecastTime='+content_forecastTime.value+'&filePosition='+content_filePosition.value+'&messageSize='+content_messageSize.value);\" >Add content</TD>\n";
        output << p1 << MODE_NONE << "&messageIndex=" << messageIndex << prod << "');\" >Cancel</TD>\n";
        break;

      case MODE_EDIT_REQUEST:
        output << p1 << MODE_EDIT_CONFIRM << prod << "&messageIndex=" << messageIndex << "&fmiParameterName='+content_fmiParameterName.value+'&fmiParameterId='+content_fmiParameterId.value+'&fmiParameterLevelId='+content_fmiParameterLevelId.value+'&parameterLevel='+content_parameterLevel.value+'&flags='+content_flags.value+'&sourceId='+content_sourceId.value+'&forecastType='+content_forecastType.value+'&forecastNumber='+content_forecastNumber.value+'&geometryId='+content_geometryId.value+'&aggregationId='+content_aggregationId.value+'&aggregationPeriod='+content_aggregationPeriod.value+'&processingTypeId='+content_processingTypeId.value+'&processingTypeValue1='+content_processingTypeValue1.value+'&processingTypeValue2='+content_processingTypeValue2.value+'&modificationTime='+content_modificationTime.value+'&deletionTime='+content_deletionTime.value+'&forecastTime='+content_forecastTime.value+'&filePosition='+content_filePosition.value+'&messageSize='+content_messageSize.value);\" >Update content</TD>\n";
        output << p1 << MODE_NONE << "&messageIndex=" << messageIndex << prod << "');\" >Cancel</TD>\n";
        break;

      case MODE_DELETE_REQUEST:
        output << p1 << MODE_DELETE_CONFIRM << prod << "&messageIndex=" << messageIndex << "');\" >Delete content</TD>\n";
        output << p1 << MODE_NONE << "&messageIndex=" << messageIndex << prod << "');\" >Cancel</TD>\n";
        break;
      default:
        break;
    }

    output << "</TR>\n";
    output << "</TABLE>\n";
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Page content list. */

bool Browser::page_contentList(SessionManagement::SessionInfo& session,const Spine::HTTP::Request& theRequest,Spine::HTTP::Response& theResponse)
{
  try
  {
    uint sourceIdx = 0;
    session.getAttribute("grid-engine","sourceIdx",sourceIdx);
    ContentServer_sptr contentServer = mGridEngine->getContentSourceServer_sptr(sourceIdx);

    std::string sourceStr = "main";
    bool mainSource = true;

    session.getAttribute("grid-engine","source",sourceStr);

    if (sourceStr == "cache")
    {
      contentServer = mCacheContentServer;
      mainSource = false;
    }

    T::ContentInfo cInfo;
    uint nextMessageIndex = 0;
    uint maxRecords = 30;

    T::ProducerId producerId = 0;
    session.getAttribute("grid-engine","producerId",producerId);

    std::string producerName;
    session.getAttribute("grid-engine","producerName",producerName);

    T::GenerationId generationId = 0;
    session.getAttribute("grid-engine","generationId",generationId);

    std::string generationName;
    session.getAttribute("grid-engine","generationName",generationName);

    T::FileId fileId = 0;
    session.getAttribute("grid-engine","fileId",fileId);

    T::MessageIndex startMessageIndex = 0;
    session.getAttribute("grid-engine","startMessageIndex",startMessageIndex);

    T::MessageIndex messageIndex = 0;
    session.getAttribute("grid-engine","messageIndex",messageIndex);

    uint mode = 0;
    auto v = theRequest.getParameter("mode");
    if (v)
      mode = toUInt32(*v);

    if (producerId == 0 || generationId == 0  ||  fileId == 0  ||  messageIndex == 0xFFFFFFFF)
      mode = 0;

    if ((mFlags & Flags::contentModificationEnabled)  && mainSource  &&  mode >= 100 && session.mUserInfo.isUserGroupMember("grid-admin"))
    {
      cInfo.mProducerId = producerId;
      cInfo.mGenerationId = generationId;
      cInfo.mFileId = fileId;
      cInfo.mMessageIndex = messageIndex;

      modifyContent(session,theRequest,*contentServer,mode,cInfo,fileId,messageIndex);
      mode = MODE_NONE;
    }

    std::ostringstream output;

    output << "<HTML>\n";
    output << "<SCRIPT>\n";
    output << "function getPage(obj,frm,url)\n";
    output << "{\n";
    output << "  frm.location.href=url;\n";
    output << "}\n";
    output << "</SCRIPT>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?page=contentServer\">Content Server</A> / ";
    output << "<A href=\"grid-admin?page=contentInformation\">Content Information</A> / ";
    output << "<A href=\"grid-admin?page=producers&producerId=" << producerId << "\">Producers (" << esc(sourceStr) << ")</A> / <A href=\"grid-admin?page=generations&producerId=" << producerId << "&producerName=" << esc(producerName) << "&generationId=" << generationId << "\">" << esc(producerName) << "</A> / <A href=\"grid-admin?page=files&&generationId=" << generationId << "&generationName=" << esc(generationName) << "&fileId=" << fileId << "\">" << esc(generationName) << "</A> / " << fileId;
    output << "<HR>\n";
    output << "<H2>Content</H2>\n";
    output << "<HR>\n";

    output << "<TABLE border=\"1\" width=\"100%\" style=\"font-size:12;\">\n";
    output << "<TR bgColor=\"#D0D0D0\">";
    output << "<TD>MessageIndex</TD>";
    output << "<TD>FilePosition</TD>";
    output << "<TD>MessageSize</TD>";
    output << "<TD>ForecastTime</TD>";
    output << "<TD>FmiParameterId</TD>";
    output << "<TD>FmiParameterName</TD>";
    output << "<TD>FmiParameterLevelId</TD>";
    output << "<TD>ParameterLevel</TD>";
    output << "<TD>ForecastType</TD>";
    output << "<TD>ForecastNumber</TD>";
    output << "<TD>GeometryId</TD>";
    output << "<TD>AggregationId</TD>";
    output << "<TD>AggregationPeriod</TD>";
    output << "<TD>ProcessingTypeId</TD>";
    output << "<TD>ProcessingTypeValue1</TD>";
    output << "<TD>ProcessingTypeValue2</TD>";
    output << "<TD>Flags</TD>";
    output << "<TD>SourceId</TD>";
    output << "<TD>ModificationTime</TD>";
    output << "<TD>DeletionTime</TD>";
    output << "</TR>";


    T::ContentInfoList contentInfoList;
    T::ContentInfoList *cList = getContentList(*contentServer,fileId,contentInfoList);

    uint len = cList->getLength();
    writeContentRows(output,*cList,maxRecords,startMessageIndex,messageIndex,cInfo,nextMessageIndex);

    output << "</TABLE>\n";

    if (maxRecords < len)
      writeMessagePageLinks(output,startMessageIndex,nextMessageIndex,len,maxRecords);

    if ((mFlags & Flags::contentModificationEnabled) && mainSource && session.mUserInfo.isUserGroupMember("grid-admin"))
      writeContentEditor(output,mode,cInfo,fileId,messageIndex,startMessageIndex);

    output << "<HR>\n";
    output << "</BODY>\n";
    output << "</HTML>\n";

    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}





/*! \brief Engine: Reads the file information from the request parameters. The mode is cleared for invalid times. */

void Browser::readFileParameters(const Spine::HTTP::Request& theRequest,T::FileInfo& fInfo,uint& mode)
{
  try
  {
    auto v = theRequest.getParameter("server");
    if (v)
      fInfo.mServer = *v;

    v = theRequest.getParameter("name");
    if (v)
      fInfo.mName = *v;

    v = theRequest.getParameter("protocol");
    if (v)
      fInfo.mProtocol = toInt32(v->c_str());

    v = theRequest.getParameter("serverType");
    if (v)
      fInfo.mServerType = toInt32(v->c_str());

    v = theRequest.getParameter("type");
    if (v)
      fInfo.mFileType = toInt32(v->c_str());

    v = theRequest.getParameter("flags");
    if (v)
      fInfo.mFlags = toInt32(v->c_str());

    v = theRequest.getParameter("sourceId");
    if (v)
      fInfo.mSourceId = toInt32(v->c_str());

    v = theRequest.getParameter("deletionTime");
    if (v)
    {
      try
      {
        fInfo.mDeletionTime = utcTimeToTimeT(*v);
      }
      catch (...)
      {
        mode = 0;
      }
    }

    v = theRequest.getParameter("modificationTime");
    if (v)
    {
      try
      {
        fInfo.mModificationTime = utcTimeToTimeT(*v);
      }
      catch (...)
      {
        mode = 0;
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Adds, updates or deletes a file according to the mode. */

void Browser::modifyFile(SessionManagement::SessionInfo& session,const Spine::HTTP::Request& theRequest,ContentServer::ServiceInterface& contentServer,uint mode,T::FileInfo& fInfo,T::FileId& fileId)
{
  try
  {
    readFileParameters(theRequest,fInfo,mode);

    switch (mode)
    {
      case  MODE_ADD_CONFIRM:
      {
        int res = contentServer.addFileInfo(0,fInfo);
        if (res != 0)
        {
          // File addition failed
        }
        else
        {
          fileId = fInfo.mFileId;
        }
      }
      break;

      case MODE_EDIT_CONFIRM:
      {
        fInfo.mFileId = fileId;
        int res = contentServer.setFileInfo(0,fInfo);
        if (res != 0)
        {
          // File update failed
        }
      }
      break;

      case MODE_DELETE_CONFIRM:
      {
        if (fileId != 0)
        {
          int res = contentServer.deleteFileInfoById(0,fileId);
          if (res != 0)
          {
            // File deletion failed
          }
          else
          {
            fileId = 0;
            session.setAttribute("grid-engine","fileId",0);
          }
        }
      }
      break;

      case MODE_GENERATE_CONFIRM:
      {
        // ToDo : Generate content
        mode = 0;
      }
      break;
      default:
        break;
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Gets the files of the page starting from startFileId (or ending at endFileId, when set). */

void Browser::getFileInfoPage(ContentServer::ServiceInterface& contentServer,T::GenerationId generationId,T::FileId endFileId,uint maxRecords,T::FileId& startFileId,T::FileInfoList& fileInfoList)
{
  try
  {
    if (endFileId != 0)
    {
      startFileId = 0;
      mCacheContentServer->getFileInfoListByGenerationId(0,generationId,endFileId,-maxRecords,fileInfoList);
      fileInfoList.sort(1);
      uint flen = fileInfoList.getLength();
      if (flen > 0)
      {
        if (flen < maxRecords)
          startFileId = 0;
        else
        {
          T::FileInfo *f = fileInfoList.getFileInfoByIndex(0);
          if (f != nullptr)
            startFileId = f->mFileId;
        }
      }
    }

    contentServer.getFileInfoListByGenerationId(0,generationId,startFileId,maxRecords,fileInfoList);
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Writes the file table rows. The selected file is copied to fInfo. */

void Browser::writeFileRows(std::ostringstream& output,T::FileInfoList& fileInfoList,uint maxRecords,T::FileId fileId,T::FileId startFileId,bool mainSource,T::FileInfo& fInfo,T::FileId& nextFileId)
{
  try
  {
    uint len = fileInfoList.getLength();
    for (uint t=0; t<len; t++)
    {
      T::FileInfo *file = fileInfoList.getFileInfoByIndex(t);
      nextFileId = file->mFileId+1;

      std::string fg = "#000000";
      std::string bg = "#FFFFFF";

      if (file->mDeletionTime > 0 && file->mDeletionTime < (time(nullptr) + 120))
        fg = "#808080";

      if (file->mFileId == fileId)
      {
        fInfo = *file;
        fg = "#FFFFFF";
        bg = "#FF0000";
        output << "<TR style=\"background:" << bg <<"; color:" << fg << ";\" onClick=\"getPage(this,parent,'/grid-admin?page=contentList&fileId=" << file->mFileId << "&startFileId=" << startFileId << "');\" >\n";
      }
      else
      {
        output << "<TR style=\"background:" << bg <<"; color:" << fg << ";\" onmouseout=\"this.style='background:" << bg <<"; color:" << fg << R"(;'" onmouseover="this.style='background:#FFFF00; color:#000000;';" onClick="getPage(this,parent,'/grid-admin?fileId=)" << file->mFileId << "&startFileId=" << startFileId << "');\" >\n";
      }

      output << "<TD>"<< file->mFileId << "</TD>";
      if (!mainSource)
      {
        output << "<TD>"<< ((file->mFileId % 0xFF00000000L) >> 32) << "</TD>";
        output << "<TD>"<< (file->mFileId & 0xFFFFFFFF) << "</TD>";
      }
      output << "<TD>"<< esc(file->mServer) << "</TD>";
      output << "<TD>"<< esc(file->mName) << "</TD>";
      output << "<TD>"<< C_INT(file->mProtocol) << "</TD>";
      output << "<TD>"<< C_INT(file->mServerType) << "</TD>";
      output << "<TD>"<< C_INT(file->mFileType) << "</TD>";
      output << "<TD>"<< file->mFlags << "</TD>";
      output << "<TD>"<< file->mSourceId << "</TD>";
      if (file->mModificationTime > 0)
        output << "<TD>"<< utcTimeFromTimeT(file->mModificationTime) << "</TD>";
      else
        output << "<TD></TD>";

      if (file->mDeletionTime > 0)
        output << "<TD>"<< utcTimeFromTimeT(file->mDeletionTime) << "</TD>";
      else
        output << "<TD></TD>";
      output << "</TR>\n";
    }

    for (uint t=len; t<maxRecords; t++)
    {
      output << "<TR><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD>";
      if (!mainSource)
        output << "<TD>&nbsp;</TD><TD>&nbsp;</TD>";
      output << "</TR>\n";
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Writes the file editor, the file modification buttons and the file dump. */

void Browser::writeFileEditor(std::ostringstream& output,uint mode,const T::FileInfo& fInfo,T::FileId fileId,T::FileId startFileId)
{
  try
  {
    std::string prod = "&startFileId=" + toString(startFileId);

    if (mode > 0  && mode < 4)
    {
      std::string dt = "21000101T000000";
      if (fInfo.mDeletionTime > 0)
        dt = utcTimeFromTimeT(fInfo.mDeletionTime);

      std::string mt = utcTimeFromTimeT(fInfo.mModificationTime);

      std::string p1 = R"(<TR><TD width="240" bgColor="#D0D0D0">)";
      std::string p2 = R"(</TD><TD><INPUT style="width:100%;"  type="text" )";
      std::string p3 = "\"></TD></TR>";

      output << "<HR>\n";
      output << "<H2>File</H2>\n";
      output << "<TABLE border=\"1\" width=\"100%\" style=\"font-size:12;\">\n";
      output << p1 << "Id</TD><TD>"<< fInfo.mFileId << "</TD></TR>";
      output << p1 << "Server" << p2 << R"(id="file_server" value=")" << esc(fInfo.mServer) << p3;
      output << p1 << "Name<" << p2 << R"(id="file_name" value=")" << esc(fInfo.mName) << p3;
      output << p1 << "Protocol" << p2 << R"(id="file_protocol" value=")" << C_INT(fInfo.mProtocol) << p3;
      output << p1 << "ServerType" << p2 << R"(id="file_serverType" value=")" << C_INT(fInfo.mServerType) << p3;
      output << p1 << "FileType" << p2 << R"(id="file_type" value=")" << C_INT(fInfo.mFileType) << p3;
      output << p1 << "Flags" << p2 << R"(id="file_flags" value=")" << fInfo.mFlags << p3;
      output << p1 << "SourceId" << p2 << R"(id="file_sourceId" value=")" << fInfo.mSourceId << p3;
      output << p1 << "ModificationTime" << p2 << R"(id="file_modificationTime" value=")" << mt << p3;
      output << p1 << "DeletionTime" << p2 << R"(id="file_deletionTime" value=")" << dt << p3;
      output << "</TABLE>\n";
    }

    std::string bg = "#C0C0C0";
    std::string p1 = R"(<TD width="150" height="25" align="center" style="background:)" + bg + ";\" onmouseout=\"this.style='background:" + bg + R"(;'" onmouseover="this.style='background:#0000FF; color:#FFFFFF';" onClick="getPage(this,parent,'/grid-admin?mode=)";

    output << "<HR>\n";
    output << "<TABLE style=\"font-size:12;\">\n";
    output << "<TR>\n";
    switch (mode)
    {
      case MODE_NONE:
        output << p1 << MODE_ADD_REQUEST << prod << "');\" >New file</TD>\n";
        if (fileId != 0)
        {
          output << p1 << MODE_EDIT_REQUEST << prod << "&fileId=" << fileId << "');\" >Edit file</TD>\n";
          output << p1 << MODE_DELETE_REQUEST<< prod << "&fileId=" << fileId << "');\" >Delete file</TD>\n";
          output << p1 << MODE_GENERATE_REQUEST << prod << "&fileId=" << fileId << "');\" >Show dump</TD>\n";
        }
        break;

      case MODE_ADD_REQUEST:
        output << p1 << MODE_ADD_CONFIRM << prod << "&server='+file_server.value+'&name='+file_name.value+'&protocol='+file_protocol.value+'&serverType='+file_serverType.value+'&type='+file_type.value+'&flags='+file_flags.value+'&sourceId='+file_sourceId.value+'&modificationTime='+file_modificationTime.value+'&deletionTime='+file_deletionTime.value);\" >Add file</TD>\n";
        output << p1 << MODE_NONE << prod << "&fileId=" << fileId << "');\" >Cancel</TD>\n";
        break;

      case MODE_EDIT_REQUEST:
        output << p1 << MODE_EDIT_CONFIRM << prod << "&fileId=" << fileId << "&server='+encodeURIComponent(file_server.value)+'&name='+encodeURIComponent(file_name.value)+'&protocol='+file_protocol.value+'&serverType='+file_serverType.value+'&type='+file_type.value+'&flags='+file_flags.value+'&sourceId='+file_sourceId.value+'&modificationTime='+file_modificationTime.value+'&deletionTime='+file_deletionTime.value);\" >Update file</TD>\n";
        output << p1 << MODE_NONE << prod << "&fileId=" << fileId << "');\" >Cancel</TD>\n";
        break;

      case MODE_DELETE_REQUEST:
        output << p1 << MODE_DELETE_CONFIRM << prod << "&fileId=" << fileId << "');\" >Delete file</TD>\n";
        output << p1 << MODE_NONE << prod << "&fileId=" << fileId << "');\" >Cancel</TD>\n";
        break;

      case MODE_GENERATE_REQUEST:
        output << p1 << MODE_GENERATE_CONFIRM << prod << "&fileId=" << fileId << "');\" >Generate content</TD>\n";
        output << p1 << MODE_NONE << prod << "&fileId=" << fileId << "');\" >Cancel</TD>\n";
        break;
      default:
        break;
    }

    output << "</TR>\n";
    output << "</TABLE>\n";

    if (mode == MODE_GENERATE_REQUEST)
    {
      output << "<HR>\n";
      try
      {
        output << "<PRE style=\"background-color: #F0F0F0;\">\n";
        output << "\n";
        SmartMet::GRID::GridFile gridFile;
        gridFile.read(fInfo.mName,100);
        gridFile.print(output,0,0);
        output << "\n";
        output << "</PRE>\n";
      }
      catch (...)
      {
        Fmi::Exception exception(BCP, "Operation failed!", nullptr);
        output << exception.getHtmlStackTrace();
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Page files. */

bool Browser::page_files(SessionManagement::SessionInfo& session,const Spine::HTTP::Request& theRequest,Spine::HTTP::Response& theResponse)
{
  try
  {
    uint sourceIdx = 0;
    session.getAttribute("grid-engine","sourceIdx",sourceIdx);
    ContentServer_sptr contentServer = mGridEngine->getContentSourceServer_sptr(sourceIdx);

    std::string sourceStr = "main";
    bool mainSource = true;

    session.getAttribute("grid-engine","source",sourceStr);

    if (sourceStr == "cache")
    {
      contentServer = mCacheContentServer;
      mainSource = false;
    }

    T::FileId nextFileId = 0;
    uint maxRecords = 30;

    T::FileInfo fInfo;

    T::ProducerId producerId = 0;
    session.getAttribute("grid-engine","producerId",producerId);

    std::string producerName;
    session.getAttribute("grid-engine","producerName",producerName);

    T::GenerationId prevGenerationId = 0;
    session.getAttribute("grid-engine","prevGenerationId",prevGenerationId);

    T::GenerationId generationId = 0;
    session.getAttribute("grid-engine","generationId",generationId);

    std::string generationName;
    session.getAttribute("grid-engine","generationName",generationName);

    T::FileId fileId = 0;
    session.getAttribute("grid-engine","fileId",fileId);

    T::FileId startFileId = 0;
    session.getAttribute("grid-engine","startFileId",startFileId);

    T::FileId endFileId = 0;
    session.getAttribute("grid-engine","endFileId",endFileId);

    if (generationId != prevGenerationId)
    {
      startFileId = 0;
    }

    session.setAttribute("grid-engine","prevGenerationId",generationId);
    session.setAttribute("grid-engine","messageIndex",0);
    session.setAttribute("grid-engine","startMessageIndex",0);

    uint mode = 0;
    auto v = theRequest.getParameter("mode");
    if (v)
      mode = toUInt32(*v);

    if (producerId == 0 || generationId == 0)
      mode = 0;

    if ((mFlags & Flags::contentModificationEnabled) && mainSource  && mode >= 100 && session.mUserInfo.isUserGroupMember("grid-admin"))
    {
      fInfo.mProducerId = producerId;
      fInfo.mGenerationId = generationId;
      modifyFile(session,theRequest,*contentServer,mode,fInfo,fileId);
      mode = 0;
    }

    std::ostringstream output;

    output << "<HTML>\n";
    output << "<SCRIPT>\n";
    output << "function getPage(obj,frm,url)\n";
    output << "{\n";
    output << "  frm.location.href=url;\n";
    output << "}\n";
    output << "</SCRIPT>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?page=contentServer\">Content Server</A> / ";
    output << "<A href=\"grid-admin?page=contentInformation\">Content Information</A> / ";
    output << "<A href=\"grid-admin?page=producers&producerId=" << producerId << "\">Producers (" << esc(sourceStr) << ")</A> / <A href=\"grid-admin?page=generations&producerId=" << producerId << "&producerName=" << esc(producerName) << "&generationId=" << generationId << "\">" << esc(producerName) << "</A> / " + esc(generationName);
    output << "<HR>\n";
    output << "<H2>Files</H2>\n";
    output << "<HR>\n";

    output << "<TABLE border=\"1\" width=\"100%\" style=\"font-size:12;\">\n";
    output << "<TR bgColor=\"#D0D0D0\">";
    output << "<TD>Id</TD>";
    if (!mainSource)
    {
      output << "<TD>StorageId</TD>";
      output << "<TD>LocalId</TD>";
    }
    output << "<TD>Server</TD>";
    output << "<TD>Name</TD>";
    output << "<TD>Protocol</TD>";
    output << "<TD>ServerType</TD>";
    output << "<TD>FileType</TD>";
    output << "<TD>Flags</TD>";
    output << "<TD>SourceId</TD>";
    output << "<TD>ModificationTime</TD>";
    output << "<TD>DeletionTime</TD>";
    output << "</TR>\n";

    T::FileInfoList fileInfoList;
    getFileInfoPage(*contentServer,generationId,endFileId,maxRecords,startFileId,fileInfoList);

    uint len = fileInfoList.getLength();
    writeFileRows(output,fileInfoList,maxRecords,fileId,startFileId,mainSource,fInfo,nextFileId);

    output << "</TABLE>\n";

    if (startFileId > 0 || len >= maxRecords)
      writeFilePageLinks(output,startFileId,nextFileId,len,maxRecords);

    if ((mFlags & Flags::contentModificationEnabled) && mainSource && session.mUserInfo.isUserGroupMember("grid-admin"))
      writeFileEditor(output,mode,fInfo,fileId,startFileId);

    output << "<HR>\n";

    output << "</BODY>\n";
    output << "</HTML>\n";


    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}





/*! \brief Engine: Reads the generation information from the request parameters. The mode is cleared for invalid times. */

void Browser::readGenerationParameters(const Spine::HTTP::Request& theRequest,T::GenerationInfo& gInfo,uint& mode)
{
  try
  {
    auto v = theRequest.getParameter("name");
    if (v)
      gInfo.mName = *v;

    v = theRequest.getParameter("analysisTime");
    if (v)
      gInfo.mAnalysisTime = *v;

    v = theRequest.getParameter("description");
    if (v)
      gInfo.mDescription = *v;

    v = theRequest.getParameter("flags");
    if (v)
      gInfo.mFlags = toInt32(v->c_str());

    v = theRequest.getParameter("sourceId");
    if (v)
      gInfo.mSourceId = toInt32(v->c_str());

    v = theRequest.getParameter("status");
    if (v)
      gInfo.mStatus = toInt32(v->c_str());

    v = theRequest.getParameter("deletionTime");
    if (v)
    {
      try
      {
        gInfo.mDeletionTime = utcTimeToTimeT(*v);
      }
      catch (...)
      {
        mode = 0;
      }
    }

    v = theRequest.getParameter("modificationTime");
    if (v)
    {
      try
      {
        gInfo.mModificationTime = utcTimeToTimeT(*v);
      }
      catch (...)
      {
        mode = 0;
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Adds, updates or deletes a generation according to the mode. */

void Browser::modifyGeneration(SessionManagement::SessionInfo& session,const Spine::HTTP::Request& theRequest,ContentServer::ServiceInterface& contentServer,uint mode,T::GenerationInfo& gInfo,T::GenerationId& generationId)
{
  try
  {
    readGenerationParameters(theRequest,gInfo,mode);

    switch (mode)
    {
      case MODE_ADD_CONFIRM:
      {
        int res = contentServer.addGenerationInfo(0,gInfo);
        if (res != 0)
        {
          // Generation addition failed
        }
        else
        {
          generationId = gInfo.mGenerationId;
        }
      }
      break;

      case MODE_EDIT_CONFIRM:
      {
        gInfo.mGenerationId = generationId;
        int res = contentServer.setGenerationInfo(0,gInfo);
        if (res != 0)
        {
          // Generation update failed
        }
      }
      break;

      case MODE_DELETE_CONFIRM:
      {
        if (generationId != 0)
        {
          int res = contentServer.deleteGenerationInfoById(0,generationId);
          if (res != 0)
          {
            // Generation deletion failed
          }
          else
          {
            generationId = 0;
            session.setAttribute("grid-engine","generationId",0);
          }
        }
      }
      break;
      default:
        break;
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Writes the generation table rows. The selected generation is copied to gInfo. */

void Browser::writeGenerationRows(std::ostringstream& output,T::GenerationInfoList& generationInfoList,uint maxRecords,uint startGenerationIndex,T::GenerationId generationId,bool mainSource,T::GenerationInfo& gInfo)
{
  try
  {
    for (uint t=0; t<maxRecords; t++)
    {
      T::GenerationInfo *generation = generationInfoList.getGenerationInfoByIndex(startGenerationIndex+t);
      if (generation != nullptr)
      {
        std::string fg = "#000000";
        std::string bg = "#FFFFFF";

        if (generation->mDeletionTime > 0 && generation->mDeletionTime < (time(nullptr) + 120))
          fg = "#808080";

        if (generation->mGenerationId == generationId)
        {
          gInfo = *generation;
          fg = "#FFFFFF";
          bg = "#FF0000";
          output << "<TR style=\"background:" << bg << "; color:" << fg << ";\" onClick=\"getPage(this,parent,'/grid-admin?page=files&generationId=" << generation->mGenerationId << "&generationName=" << esc(generation->mName) << "');\" >\n";
        }
        else
        {
          output << "<TR style=\"background:" << bg << "; color:" << fg << ";\" onmouseout=\"this.style='background:" << bg << "; color:" << fg << R"(;'" onmouseover="this.style='background:#FFFF00; color:#000000;';" onClick="getPage(this,parent,'/grid-admin?page=generations&startGenerationIndex=)" << startGenerationIndex << "&generationId=" << generation->mGenerationId << "&generationName=" << esc(generation->mName) << "');\" >\n";
        }


        writeGenerationCells(output,*generation,mainSource);

        output << "</TR>";
      }
      else
      {
        output << "<TR><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD>";
        if (!mainSource)
          output << "<TD>&nbsp;</TD><TD>&nbsp;</TD>";
        output << "</TR>\n";
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Writes the generation editor and the generation modification buttons. */

void Browser::writeGenerationEditor(std::ostringstream& output,uint mode,const T::GenerationInfo& gInfo,T::GenerationId generationId,uint startGenerationIndex)
{
  try
  {
    std::string prod = "&startGenerationIndex=" + std::to_string(startGenerationIndex);

    if (mode > 0  && mode < 100)
    {
      std::string dt = "21000101T000000";
      if (gInfo.mDeletionTime > 0)
        dt = utcTimeFromTimeT(gInfo.mDeletionTime);

      std::string mt = utcTimeFromTimeT(gInfo.mModificationTime);
      std::string p1 = R"(<TR><TD width="240" bgColor="#D0D0D0">)";
      std::string p2 = R"(</TD><TD><INPUT style="width:100%;" type="text" )";
      std::string p3 = "\"></TD></TR>";

      output << "<HR>\n";
      output << "<H2>Generation</H2>\n";
      output << "<TABLE border=\"1\" width=\"100%\" style=\"font-size:12;\">\n";
      output << p1 << "Id</TD><TD>"<< gInfo.mGenerationId << "</TD></TR>";
      output << p1 << "Name" << p2 << R"(id="generation_name" value=")" << esc(gInfo.mName) << p3;
      output << p1 << "Description" << p2 << R"(id="generation_description" value=")" << esc(gInfo.mDescription) << p3;
      output << p1 << "AnalysisTime" << p2 << R"(id="generation_analysisTime" value=")" << esc(gInfo.mAnalysisTime) << p3;
      output << p1 << "Flags" << p2 << R"(id="generation_flags" value=")" << gInfo.mFlags << p3;
      output << p1 << "SourceId" << p2 << R"(id="generation_sourceId" value=")" << gInfo.mSourceId << p3;
      output << p1 << "Status" << p2 << R"(id="generation_status" value=")" << (int)gInfo.mStatus << p3;
      output << p1 << "ModificationTime" << p2 << R"(id="generation_modificationTime" value=")" << mt << p3;
      output << p1 << "DeletionTime" << p2 << R"(id="generation_deletionTime" value=")" << dt << p3;
      output << "</TABLE>\n";
    }

    std::string bg = "#C0C0C0";
    std::string p1 = R"(<TD width="150" height="25" align="center" style="background:)" + bg + ";\" onmouseout=\"this.style='background:" + bg + R"(;'" onmouseover="this.style='background:#0000FF; color:#FFFFFF';" onClick="getPage(this,parent,'/grid-admin?mode=)";

    output << "<HR>\n";
    output << "<TABLE style=\"font-size:12;\">\n";
    output << "<TR>\n";
    switch (mode)
    {
      case MODE_NONE:
        output << p1 << MODE_ADD_REQUEST << prod << "');\" >New generation</TD>\n";
        if (generationId != 0)
        {
          output << p1 << MODE_EDIT_REQUEST << prod << "&generationId=" << generationId << "');\" >Edit generation</TD>\n";
          output << p1 << MODE_DELETE_REQUEST << prod << "&generationId=" << generationId << "');\" >Delete generation</TD>\n";
        }
        break;

      case MODE_ADD_REQUEST:
        output << p1 << MODE_ADD_CONFIRM << prod << "&name='+generation_name.value+'&analysisTime='+generation_analysisTime.value+'&description='+generation_description.value+'&flags='+generation_flags.value+'&sourceId='+generation_sourceId.value+'&status='+generation_status.value+'&deletionTime='+generation_deletionTime.value+'&modificationTime='+generation_modificationTime.value);\" >Add generation</TD>\n";
        output << p1 << MODE_NONE << prod << "&generationId=" << generationId << "');\" >Cancel</TD>\n";
        break;

      case MODE_EDIT_REQUEST:
        output << p1 << MODE_EDIT_CONFIRM << prod << "&generationId=" << generationId << "&name='+generation_name.value+'&analysisTime='+generation_analysisTime.value+'&description='+generation_description.value+'&flags='+generation_flags.value+'&sourceId='+generation_sourceId.value+'&status='+generation_status.value+'&deletionTime='+generation_deletionTime.value+'&modificationTime='+generation_modificationTime.value);\" >Update generation</TD>\n";
        output << p1 << MODE_NONE << prod << "&generationId=" << generationId << "');\" >Cancel</TD>\n";
        break;

      case MODE_DELETE_REQUEST:
        output << p1 << MODE_DELETE_CONFIRM << prod << "&generationId=" << generationId << "');\" >Delete generation</TD>\n";
        output << p1 << MODE_NONE << prod << "&generationId=" << generationId << "');\" >Cancel</TD>\n";
        break;
      default:
        break;
    }

    output << "</TR>\n";
    output << "</TABLE>\n";
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Page generations. */

bool Browser::page_generations(SessionManagement::SessionInfo& session,const Spine::HTTP::Request& theRequest,Spine::HTTP::Response& theResponse)
{
  try
  {
    uint sourceIdx = 0;
    session.getAttribute("grid-engine","sourceIdx",sourceIdx);
    ContentServer_sptr contentServer = mGridEngine->getContentSourceServer_sptr(sourceIdx);

    std::string sourceStr = "main";
    bool mainSource = true;

    session.getAttribute("grid-engine","source",sourceStr);

    if (sourceStr == "cache")
    {
      contentServer = mCacheContentServer;
      mainSource = false;
    }

    uint maxRecords = 30;
    T::GenerationInfo gInfo;

    T::ProducerId prevProducerId = 0;
    session.getAttribute("grid-engine","prevProducerId",prevProducerId);

    T::ProducerId producerId = 0;
    session.getAttribute("grid-engine","producerId",producerId);

    std::string producerName;
    session.getAttribute("grid-engine","producerName",producerName);

    T::GenerationId generationId = 0;
    session.getAttribute("grid-engine","generationId",generationId);

    uint startGenerationIndex = 0;
    session.getAttribute("grid-engine","startGenerationIndex",startGenerationIndex);

    if (producerId != prevProducerId)
    {
      startGenerationIndex = 0;
      session.setAttribute("grid-engine","startGenerationIndex",startGenerationIndex);
    }

    session.setAttribute("grid-engine","prevProducerId",producerId);

    session.setAttribute("grid-engine","fileId",0);
    session.setAttribute("grid-engine","startFileId",0);
    session.setAttribute("grid-engine","endFileId",0);

    uint mode = 0;
    auto v = theRequest.getParameter("mode");
    if (v)
      mode = toUInt32(*v);


    if (producerId == 0)
      mode = 0;

    if ((mFlags & Flags::contentModificationEnabled) &&  mainSource && mode >= 100 && session.mUserInfo.isUserGroupMember("grid-admin"))
    {
      gInfo.mProducerId = producerId;
      modifyGeneration(session,theRequest,*contentServer,mode,gInfo,generationId);
      mode = 0;
    }

    std::ostringstream output;

    output << "<HTML>\n";
    output << "<SCRIPT>\n";
    output << "function getPage(obj,frm,url)\n";
    output << "{\n";
    output << "  frm.location.href=url;\n";
    output << "}\n";
    output << "</SCRIPT>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?page=contentServer\">Content Server</A> / ";
    output << "<A href=\"grid-admin?page=contentInformation\">Content Information</A> / ";
    output << "<A href=\"grid-admin?page=producers&producerId=" << producerId << "\">Producers (" << esc(sourceStr) << ")</A> / " + esc(producerName);
    output << "<HR>\n";
    output << "<H2>Generations</H2>\n";
    output << "<HR>\n";

    output << "<TABLE border=\"1\" width=\"100%\" style=\"font-size:12;\">\n";
    output << "<TR bgColor=\"#D0D0D0\">";
    output << "<TD>Id</TD>";

    if (!mainSource)
    {
      output << "<TD>StorageId</TD>";
      output << "<TD>LocalId</TD>";
    }

    output << "<TD>Name</TD>";
    output << "<TD>Description</TD>";
    output << "<TD>AnalysisTime</TD>";
    output << "<TD>Flags</TD>";
    output << "<TD>SourceId</TD>";
    output << "<TD>Status</TD>";
    output << "<TD>ModificationTime</TD>";
    output << "<TD>DeletionTime</TD>";
    output << "</TR>";


    T::GenerationInfoList generationInfoList;
    contentServer->getGenerationInfoListByProducerId(0,producerId,generationInfoList);

    uint len = generationInfoList.getLength();
    writeGenerationRows(output,generationInfoList,maxRecords,startGenerationIndex,generationId,mainSource,gInfo);

    output << "</TABLE>\n";

    if (startGenerationIndex > 0 || len >= maxRecords)
      writeIndexPageLinks(output,"startGenerationIndex",startGenerationIndex,maxRecords,len);

    if ((mFlags & Flags::contentModificationEnabled) && mainSource && session.mUserInfo.isUserGroupMember("grid-admin"))
      writeGenerationEditor(output,mode,gInfo,generationId,startGenerationIndex);

    output << "<HR>\n";
    output << "</BODY>\n";
    output << "</HTML>\n";


    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}





/*! \brief Engine: Adds, updates or deletes a producer according to the mode. */

void Browser::modifyProducer(SessionManagement::SessionInfo& session,const Spine::HTTP::Request& theRequest,ContentServer::ServiceInterface& contentServer,uint mode,T::ProducerInfo& pInfo,T::ProducerId& producerId)
{
  try
  {
    auto v = theRequest.getParameter("name");
    if (v)
      pInfo.mName = *v;

    v = theRequest.getParameter("title");
    if (v)
      pInfo.mTitle = *v;

    v = theRequest.getParameter("description");
    if (v)
      pInfo.mDescription = *v;

    v = theRequest.getParameter("flags");
    if (v)
      pInfo.mFlags = toInt32(v->c_str());

    v = theRequest.getParameter("sourceId");
    if (v)
      pInfo.mSourceId = toInt32(v->c_str());

    switch (mode)
    {
      case MODE_ADD_CONFIRM:
      {
        int res = contentServer.addProducerInfo(0,pInfo);
        if (res != 0)
        {
          // Producer add failed
        }
        else
        {
          producerId = pInfo.mProducerId;
        }
      }
      break;

      case MODE_EDIT_CONFIRM:
      {
        pInfo.mProducerId = producerId;
        int res = contentServer.setProducerInfo(0,pInfo);
        if (res != 0)
        {
          // Producer update failed
        }
      }
      break;

      case MODE_DELETE_CONFIRM:
      {
        if (producerId != 0)
        {
          int res = contentServer.deleteProducerInfoById(0,producerId);
          if (res != 0)
          {
            // Producer delete failed
          }
          else
          {
            producerId = 0;
            session.setAttribute("grid-engine","producerId",0);
          }
        }
      }
      break;
      default:
        break;
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Writes the producer table rows. The selected producer is copied to pInfo. */

void Browser::writeProducerRows(std::ostringstream& output,T::ProducerInfoList& producerInfoList,uint maxRecords,uint startProducerIndex,T::ProducerId producerId,bool mainSource,T::ProducerInfo& pInfo)
{
  try
  {
    std::string fg = "#000000";
    std::string bg = "#FFFFFF";

    for (uint t=0; t<maxRecords; t++)
    {
      T::ProducerInfo *producer = producerInfoList.getProducerInfoByIndex(t+startProducerIndex);
      if (producer != nullptr)
      {
        if (producer->mProducerId == producerId)
        {
          fg = "#FFFFFF";
          bg = "#FF0000";
          pInfo = *producer;
          output << "<TR style=\"background:" << bg << "; color:" << fg << ";\" onClick=\"getPage(this,parent,'/grid-admin?page=generations&producerId=" << producer->mProducerId << "&producerName=" << esc(producer->mName) << "');\" >\n";
        }
        else
        {
          fg = "#000000";
          bg = "#FFFFFF";
          output << "<TR style=\"background:" << bg << "; color:" << fg << ";\" onmouseout=\"this.style='background:" << bg <<"; color:" << fg << R"(;'" onmouseover="this.style='background:#FFFF00; color:#000000;';" onClick="getPage(this,parent,'/grid-admin?startProducerIndex=)" << startProducerIndex << "&producerId=" << producer->mProducerId << "&producerName=" << esc(producer->mName) << "');\" >\n";
        }

        output << "<TD>"<< producer->mProducerId << "</TD>";
        if (!mainSource)
        {
          output << "<TD>"<< ((producer->mProducerId % 0xFF000000) >> 24) << "</TD>";
          output << "<TD>"<< (producer->mProducerId & 0x00FFFFFF) << "</TD>";
        }
        output << "<TD>"<< esc(producer->mName) << "</TD>";
        output << "<TD>"<< esc(producer->mTitle) << "</TD>";
        output << "<TD>"<< esc(producer->mDescription) << "</TD>";
        output << "<TD>"<< producer->mFlags << "</TD>";
        output << "<TD>"<< producer->mSourceId << "</TD>";
        output << "</TR>";
      }
      else
      {
        output << "<TR><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD><TD>&nbsp;</TD></TR>\n";
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Writes the producer editor and the producer modification buttons. */

void Browser::writeProducerEditor(std::ostringstream& output,uint mode,const T::ProducerInfo& pInfo,T::ProducerId producerId)
{
  try
  {
    if (mode > 0  && mode < 100)
    {
      std::string p1 = R"(<TR><TD width="240" bgColor="#D0D0D0">)";
      std::string p2 = R"(</TD><TD><INPUT style="width:100%;" type="text" )";
      std::string p3 = "\"></TD></TR>";

      output << "<HR>\n";
      output << "<H2>Producer</H2>\n";
      output << "<TABLE border=\"1\" width=\"100%\" style=\"font-size:12;\">\n";
      output << p1 << "Id</TD><TD>"<< pInfo.mProducerId << "</TD></TR>";
      output << p1 << "Name" << p2 << R"(id="producer_name" value=")" << esc(pInfo.mName) << p3;
      output << p1 << "Title" << p2 << R"(id="producer_title" value=")" << esc(pInfo.mTitle) << p3;
      output << p1 << "Description" << p2 << R"(id="producer_description" value=")" << esc(pInfo.mDescription) << p3;
      output << p1 << "Flags" << p2 << R"(id="producer_flags" value=")" << pInfo.mFlags << p3;
      output << p1 << "SourceId" << p2 << R"(id="producer_sourceId" value=")" << pInfo.mSourceId << p3;
      output << "</TABLE>\n";
    }

    std::string bg = "#C0C0C0";
    std::string p1 = R"(<TD width="150" height="25" align="center" style="background:)" + bg + ";\" onmouseout=\"this.style='background:" + bg + R"(;'" onmouseover="this.style='background:#0000FF; color:#FFFFFF';" onClick="getPage(this,parent,'/grid-admin?mode=)";

    output << "<HR>\n";
    output << "<TABLE style=\"font-size:12;\">\n";
    output << "<TR>\n";
    switch (mode)
    {
      case MODE_NONE:
        output << p1 << MODE_ADD_REQUEST << ">');\" >New producer</TD>\n";
        if (producerId != 0)
        {
          output << p1 << MODE_EDIT_REQUEST << "&producerId=" << producerId << "');\" >Edit producer</TD>\n";
          output << p1 << MODE_DELETE_REQUEST << "&producerId=" << producerId << "');\" >Delete producer</TD>\n";
        }
        break;

      case MODE_ADD_REQUEST:
        output << p1 << MODE_ADD_CONFIRM << "&name='+producer_name.value+'&title='+producer_title.value+'&description='+producer_description.value+'&flags='+producer_flags.value+'&sourceId='+producer_sourceId.value);\" >Add producer</TD>\n";
        output << p1 << MODE_NONE << "&producerId=" << producerId << "');\" >Cancel</TD>\n";
        break;

      case MODE_EDIT_REQUEST:
        output << p1 << MODE_EDIT_CONFIRM << "&producerId=" << producerId << "&name='+producer_name.value+'&title='+producer_title.value+'&description='+producer_description.value+'&flags='+producer_flags.value+'&sourceId='+producer_sourceId.value);\" >Update producer</TD>\n";
        output << p1 << MODE_NONE << "&producerId=" << producerId << "');\" >Cancel</TD>\n";
        break;

      case MODE_DELETE_REQUEST:
        output << p1 << MODE_DELETE_CONFIRM << "&producerId=" << producerId << "');\" >Delete producer</TD>\n";
        output << p1 << MODE_NONE << "&producerId=" << producerId << "');\" >Cancel</TD>\n";
        break;
      default:
        break;
    }

    output << "</TR>\n";
    output << "</TABLE>\n";
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



/*! \brief Engine: Page producers. */

bool Browser::page_producers(SessionManagement::SessionInfo& session,const Spine::HTTP::Request& theRequest,Spine::HTTP::Response& theResponse)
{
  try
  {
    uint sourceIdx = 0;
    session.getAttribute("grid-engine","sourceIdx",sourceIdx);
    ContentServer_sptr contentServer = mGridEngine->getContentSourceServer_sptr(sourceIdx);

    std::string sourceStr = "main";
    bool mainSource = true;

    session.getAttribute("grid-engine","source",sourceStr);

    if (sourceStr == "cache")
    {
      contentServer = mCacheContentServer;
      mainSource = false;
    }

    T::ProducerInfo pInfo;
    uint maxRecords = 30;

    T::ProducerId producerId = 0;
    session.getAttribute("grid-engine","producerId",producerId);

    uint startProducerIndex = 0;
    session.getAttribute("grid-engine","startProducerIndex",startProducerIndex);

    uint mode = 0;
    auto modeStr = theRequest.getParameter("mode");
    if (modeStr)
      mode = toInt32(modeStr->c_str());



    if ((mFlags & Flags::contentModificationEnabled) && mainSource  &&  mode >= 100 && session.mUserInfo.isUserGroupMember("grid-admin"))
    {
      modifyProducer(session,theRequest,*contentServer,mode,pInfo,producerId);
      mode = 0;
    }

    std::ostringstream output;

    output << "<HTML>\n";
    output << "<SCRIPT>\n";
    output << "function getPage(obj,frm,url)\n";
    output << "{\n";
    output << "  frm.location.href=url;\n";
    output << "}\n";
    output << "</SCRIPT>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=contentServer\">Content Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=contentInformation\">Content Information</A> / ";
    output << "<HR>\n";
    output << "<H2>Producers (" << esc(sourceStr) << ")</H2>\n";
    output << "<HR>\n";

    output << "<TABLE border=\"1\" width=\"100%\" style=\"font-size:12;\">\n";
    output << "<TR bgColor=\"#D0D0D0\">";
    output << "<TD>Id</TD>";
    if (!mainSource)
    {
      output << "<TD>StorageId</TD>";
      output << "<TD>LocalId</TD>";
    }
    output << "<TD>Name</TD>";
    output << "<TD>Title</TD>";
    output << "<TD>Description</TD>";
    output << "<TD>Flags</TD>";
    output << "<TD>SourceId</TD>";
    output << "</TR>";

    T::ProducerInfoList producerInfoList;
    contentServer->getProducerInfoList(0,producerInfoList);

    uint len = producerInfoList.getLength();
    writeProducerRows(output,producerInfoList,maxRecords,startProducerIndex,producerId,mainSource,pInfo);
    output << "</TABLE>\n";

    if (startProducerIndex > 0 || len >= maxRecords)
      writeIndexPageLinks(output,"startProducerIndex",startProducerIndex,maxRecords,len);

    if ((mFlags & Flags::contentModificationEnabled) && mainSource && session.mUserInfo.isUserGroupMember("grid-admin"))
      writeProducerEditor(output,mode,pInfo,producerId);

    output << "<HR>\n";

    output << "</BODY>\n";
    output << "</HTML>\n";


    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Page content information. */

bool Browser::page_contentInformation(const SessionManagement::SessionInfo& /*session*/,const Spine::HTTP::Request& /*theRequest*/,Spine::HTTP::Response& theResponse)
{
  try
  {
    auto contentSources = mGridEngine->getContentSources();

    std::ostringstream output;

    output << "<HTML>\n";
    output << "<BODY style=\"font-size:12;\">\n";
    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=contentServer\">Content Server</A> / ";
    output << "<HR>\n";
    output << "<H2>Content information</H2>\n";
    output << "<HR>\n";
    output << "<OL>\n";
    output << "  <LI>";
    output << "    Content storages";
    output << "    <OL>\n";
    uint idx = 0;
    for (auto& contentSource : contentSources)
    {
      std::string sourceStr = contentSource.mType + " " + std::to_string(idx);
      if (contentSource.mType == "redis")
        sourceStr = "Redis:" + contentSource.mRedisAddress + ":" + std::to_string(contentSource.mRedisPort) + ":" + contentSource.mRedisTablePrefix;

      output << "    <LI>";
      output << "      <A href=\"/grid-admin?&target=grid-engine&page=producers&startProducerIndex=0&source=" << esc(sourceStr) << "&sourceIdx=" << idx << "\">" << esc(sourceStr) << "</A>\n";
      output << "    </LI>";
      idx++;
    }
    output << "    </OL>\n";
    output << "  </LI>";
    output << "  <LI>";
    output << "     <A href=\"/grid-admin?&target=grid-engine&page=producers&startProducerIndex=0&source=cache\">Cached content information (Grid Engine)</A>";
    output << "  </LI>";
    output << "</OL>\n";
    output << "<HR>\n";
    output << "</BODY>\n";
    output << "</HTML>\n";


    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Page content server. */

bool Browser::page_contentServer(const SessionManagement::SessionInfo& /*session*/,const Spine::HTTP::Request& /*theRequest*/,Spine::HTTP::Response& theResponse)
{
  try
  {
    auto contentSources = mGridEngine->getContentSources();

    std::ostringstream output;

    output << "<HTML>\n";
    output << "<BODY style=\"font-size:12;\">\n";
    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<HR>\n";
    output << "<H2>Content Server</H2>\n";
    output << "<HR>\n";
    output << "<OL>\n";
    output << "  <LI>";
    output << "    <A href=\"/grid-admin?&target=grid-engine&page=contentInformation\">Content Information</A>";
    output << "    <OL>\n";
    output << "      <LI>";
    output << "                    Content storages";
    output << "                    <OL>\n";

    uint idx = 0;
    for (auto& contentSource : contentSources)
    {
      std::string sourceStr = contentSource.mType + " " + std::to_string(idx);
      if (contentSource.mType == "redis")
        sourceStr = "Redis:" + contentSource.mRedisAddress + ":" + std::to_string(contentSource.mRedisPort) + ":" + contentSource.mRedisTablePrefix;

      output << "                      <LI>";
      output << "                        <A href=\"/grid-admin?&target=grid-engine&page=producers&startProducerIndex=0&source=" << esc(sourceStr) << "&sourceIdx=" << idx << "\">" << esc(sourceStr) << "</A>\n";
      output << "                      </LI>";
      idx++;
    }
    output << "      </LI>";
    output << "      <LI>";
    output << "         <A href=\"/grid-admin?&target=grid-engine&page=producers&startProducerIndex=0&source=cache\">Cached content information (Grid Engine)</A>";
    output << "      </LI>";
    output << "    </OL>\n";
    output << "  </LI>";
    output << "  <LI>";
    output << "    <H4>Logs</H4>";
    output << "    <OL>\n";
    output << "      <LI>";
    output << "         <A href=\"/grid-admin?&target=grid-engine&page=contentServer_processingLog\">Processing log</A>";
    output << "      </LI>";
    output << "      <LI>";
    output << "         <A href=\"/grid-admin?&target=grid-engine&page=contentServer_debugLog\">Debug log</A>";
    output << "      </LI>";
    output << "    </OL>\n";
    output << "  </LI>";
    output << "</OL>\n";
    output << "<HR>\n";
    output << "</BODY>\n";
    output << "</HTML>\n";


    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Page data server. */

bool Browser::page_dataServer(const SessionManagement::SessionInfo& /*session*/,const Spine::HTTP::Request& /*theRequest*/,Spine::HTTP::Response& theResponse)
{
  try
  {
    std::ostringstream output;

    output << "<HTML>\n";
    output << "<BODY style=\"font-size:12;\">\n";
    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<HR>\n";
    output << "<H2>Data Server</H2>\n";
    output << "<HR>\n";
    output << "<OL>\n";
    output << "  <LI>";
    output << "    <H4>Logs</H4>";
    output << "    <OL>\n";
    output << "      <LI>";
    output << "         <A href=\"/grid-admin?&target=grid-engine&page=dataServer_processingLog\">Processing log</A>";
    output << "      </LI>";
    output << "      <LI>";
    output << "         <A href=\"/grid-admin?&target=grid-engine&page=dataServer_debugLog\">Debug log</A>";
    output << "      </LI>";
    output << "    </OL>\n";
    output << "  </LI>";
    output << "</OL>\n";
    output << "<HR>\n";
    output << "</BODY>\n";
    output << "</HTML>\n";


    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Page query server. */

bool Browser::page_queryServer(const SessionManagement::SessionInfo& /*session*/,const Spine::HTTP::Request& /*theRequest*/,Spine::HTTP::Response& theResponse)
{
  try
  {
    std::ostringstream output;

    output << "<HTML>\n";
    output << "<BODY style=\"font-size:12;\">\n";
    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<HR>\n";
    output << "<H2>Query Server</H2>\n";
    output << "<HR>\n";
    output << "<OL>\n";
    output << "  <LI>";
    output << "    <H4>Logs</H4>";
    output << "    <OL>\n";
    output << "      <LI>";
    output << "         <A href=\"/grid-admin?&target=grid-engine&page=queryServer_processingLog\">Processing log</A>";
    output << "      </LI>";
    output << "      <LI>";
    output << "         <A href=\"/grid-admin?&target=grid-engine&page=queryServer_debugLog\">Debug log</A>";
    output << "      </LI>";
    output << "    </OL>\n";
    output << "  </LI>";
    output << "</OL>\n";
    output << "<HR>\n";
    output << "</BODY>\n";
    output << "</HTML>\n";


    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Page lua file. */

bool Browser::page_luaFile(const SessionManagement::SessionInfo& /*session*/,const Spine::HTTP::Request& theRequest,Spine::HTTP::Response& theResponse)
{
  try
  {
    auto hashStr = theRequest.getParameter("filename");
    if (!hashStr)
      return false;

    std::string filename;
    {
      std::lock_guard<std::mutex> lock(browserFilenamesMutex);
      auto fname = mFilenames.find(*hashStr);
      if (fname == mFilenames.end())
        return false;
      filename = fname->second;
    }


    std::ostringstream output;

    output << "<HTML>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=configuration\">Configuration</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=luaFiles\">LUA files</A> / ";
    output << "<HR>\n";
    output << "<H2>" << esc(filename) << "</H2>\n";
    output << "<HR>\n";

    output << "<PRE style=\"background-color: #F0F0F0;\">\n";


    output << "\n";
    includeFile(output,filename.c_str());
    output << "\n";

    output << "</PRE>\n";
    output << "<HR>\n";

    output << "</BODY>\n";
    output << "</HTML>\n";

    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Page lua files. */

bool Browser::page_luaFiles(const SessionManagement::SessionInfo& /*session*/,const Spine::HTTP::Request& /*theRequest*/,Spine::HTTP::Response& theResponse)
{
  try
  {
    ConfigurationFile configurationFile;
    configurationFile.readFile(mGridEngine->getConfigurationFileName());

    string_vec luaFiles;
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.luaFiles",luaFiles);

    std::ostringstream output;

    output << "<HTML>\n";
    output << "<SCRIPT>\n";
    output << "function getPage(obj,frm,url)\n";
    output << "{\n";
    output << "  frm.location.href=url;\n";
    output << "}\n";
    output << "</SCRIPT>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=configuration\">Configuration</A> / ";
    output << "<HR>\n";
    output << "<H2>LUA files</H2>\n";
    output << "<HR>\n";
    output << "<H3>Introduction</H3>\n";
    output << "<P>LUA files are used for the following purposes:</P> \n";
    output << "<OL>\n";
    output << "  <LI>\n";
    output << "    <B>Converting mapped parameters</B>\n";
    output << "      <P>Sometimes parameter mapping requires that the parameter values will be converted before they can be returned.\n";
    output << "      For example, the 'temperature' parameter (Celcius) is most likely mapped to a parameter that contains Kelvin values.\n";
    output << "      In this case, we have defined a conversion function (K2C or SUM) that is called in order to convert Kelvin values to \n";
    output << "      Celcius values. Conversion functions typically take only one grid parameter as input. In addition they might\n";
    output << "      take some location specific parameters (like dem, dark, daylength, etc.). The actual implementation of these \n";
    output << "      conversion functions are usually defined in LUA files.</P>\n";
    output << "  </LI>\n";
    output << "  <LI>\n";
    output << "    <B>Processing query parameters</B>\n";
    output << "      <P>LUA functions can be used for example in Timeseries queries. In this case the requested parameter values are\n";
    output << "      given as input to a LUA function (for example 'MYFUNC{Temperature;Pressure;WindSpeedMS}').</P>\n";
    output << "  </LI>\n";
    output << "</OL>\n";

    output << "<P>It is also good to realize that the most common functions (K2C,K2F,SUM,DIV,MUL,AVG,MIN,MAX,etc) are implemented \n";
    output << "with C++ for performance reasons. This means in practice that the system first checks if there is C++ implementation \n";
    output << "available, before it calls a LUA function.</P>\n";

    output << "<HR>\n";
    output << "<H3>Files</H3>\n";
    output << "<P>The current installation contains the following lua files used by the query server:</P>\n";

    output << "<TABLE border=\"1\" width=\"100%\" style=\"font-size:12;\">\n";
    output << "<TR bgColor=\"#D0D0D0\">";
    output << "<TD>Filename</TD>";
    output << "</TR>";


    std::string fg = "#000000";
    std::string bg = "#FFFFFF";

    for (auto& luaFile : luaFiles)
    {
      const std::size_t hash = Fmi::hash(luaFile);
      std::string hashStr = std::to_string(hash);
      {
        std::lock_guard<std::mutex> lock(browserFilenamesMutex);
        mFilenames.insert(std::pair<std::string,std::string>(hashStr,luaFile));
      }

      fg = "#000000";
      bg = "#FFFFFF";
      output << "<TR style=\"background:" << bg << "; color:" << fg << ";\" onmouseout=\"this.style='background:" << bg <<"; color:" << fg << R"(;'" onmouseover="this.style='background:#FFFF00; color:#000000;';" onClick="getPage(this,parent,'/grid-admin?&target=grid-engine&page=luaFile&filename=)" << hash << "');\" >\n";
      output << "<TD>"<< esc(luaFile) << "</TD>";
      output << "</TR>";

    }

    output << "</TABLE>\n";
    output << "<HR>\n";


    output << "</BODY>\n";
    output << "</HTML>\n";


    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Page parameter alias file. */

bool Browser::page_parameterAliasFile(const SessionManagement::SessionInfo& /*session*/,const Spine::HTTP::Request& theRequest,Spine::HTTP::Response& theResponse)
{
  try
  {
    auto hashStr = theRequest.getParameter("filename");
    if (!hashStr)
      return false;

    std::string filename;
    {
      std::lock_guard<std::mutex> lock(browserFilenamesMutex);
      auto fname = mFilenames.find(*hashStr);
      if (fname == mFilenames.end())
        return false;
      filename = fname->second;
    }


    std::ostringstream output;

    output << "<HTML>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=configuration\">Configuration</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=parameterAliasFiles\">Parameter alias files</A> / ";
    output << "<HR>\n";
    output << "<H2>" << esc(filename) << "</H2>\n";
    output << "<HR>\n";

    output << "<PRE style=\"background-color: #F0F0F0;\">\n";

    output << "\n";
    includeFile(output,filename.c_str());
    output << "\n";

    output << "</PRE>\n";
    output << "<HR>\n";

    output << "</BODY>\n";
    output << "</HTML>\n";

    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Page parameter alias files. */

bool Browser::page_parameterAliasFiles(const SessionManagement::SessionInfo& /*session*/,const Spine::HTTP::Request& /*theRequest*/,Spine::HTTP::Response& theResponse)
{
  try
  {
    ConfigurationFile configurationFile;
    configurationFile.readFile(mGridEngine->getConfigurationFileName());

    string_vec parameterAliasFiles;
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.aliasFiles",parameterAliasFiles);


    std::ostringstream output;

    output << "<HTML>\n";
    output << "<SCRIPT>\n";
    output << "function getPage(obj,frm,url)\n";
    output << "{\n";
    output << "  frm.location.href=url;\n";
    output << "}\n";
    output << "</SCRIPT>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=configuration\">Configuration</A> / ";
    output << "<HR>\n";
    output << "<H2>Parameter alias files</H2>\n";
    output << "<HR>\n";
    output << "<H3>Introduction</H3>\n";
    output << "<P>Parameter alias files can be used in order to create alias names for query parameters (For example,\n";
    output << "'TemperatureK' => 'T-K').Alias names are very useful when the original parameter name is long or if it \n";
    output << "contains a function (For example, 'TemperatureC' => 'SUM{T-K;-273.15}'.</P>\n";

    output << "<P>Notice that usually you should use <B>parameter mapping files</B> in order to define new  \"official\" \n";
    output << "parameter names. Alias names can be used for defining shorter names for those \"official\" names. They can be \n";
    output << "used also for translating parameter names for different languages.</P>";

    output << "<HR>\n";
    output << "<H3>Files</H3>\n";
    output << "<P>The current installation contains the following parameter alias files:</P>\n";

    output << "<TABLE border=\"1\" width=\"100%\" style=\"font-size:12;\">\n";
    output << "<TR bgColor=\"#D0D0D0\">";
    output << "<TD>Filename</TD>";
    output << "</TR>";

    std::string fg = "#000000";
    std::string bg = "#FFFFFF";

    for (auto& parameterAliasFile : parameterAliasFiles)
    {
      const std::size_t hash = Fmi::hash(parameterAliasFile);
      std::string hashStr = std::to_string(hash);
      {
        std::lock_guard<std::mutex> lock(browserFilenamesMutex);
        mFilenames.insert(std::pair<std::string,std::string>(hashStr,parameterAliasFile));
      }

      fg = "#000000";
      bg = "#FFFFFF";
      output << "<TR style=\"background:" << bg << "; color:" << fg << ";\" onmouseout=\"this.style='background:" << bg <<"; color:" << fg << R"(;'" onmouseover="this.style='background:#FFFF00; color:#000000;';" onClick="getPage(this,parent,'/grid-admin?&target=grid-engine&page=parameterAliasFile&filename=)" << hash << "');\" >\n";
      output << "<TD>"<< esc(parameterAliasFile) << "</TD>";
      output << "</TR>";

    }

    output << "</TABLE>\n";
    output << "<HR>\n";
    output << "</BODY>\n";
    output << "</HTML>\n";


    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Page producer mapping file. */

bool Browser::page_producerMappingFile(const SessionManagement::SessionInfo& /*session*/,const Spine::HTTP::Request& theRequest,Spine::HTTP::Response& theResponse)
{
  try
  {
    auto hashStr = theRequest.getParameter("filename");
    if (!hashStr)
      return false;

    std::string filename;
    {
      std::lock_guard<std::mutex> lock(browserFilenamesMutex);
      auto fname = mFilenames.find(*hashStr);
      if (fname == mFilenames.end())
        return false;
      filename = fname->second;
    }


    std::ostringstream output;

    output << "<HTML>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=configuration\">Configuration</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=producerMappingFiles\">Producer mapping files</A> / ";
    output << "<HR>\n";
    output << "<H2>" << esc(filename) << "</H2>\n";
    output << "<HR>\n";

    output << "<PRE style=\"background-color: #F0F0F0;\">\n";

    output << "\n";
    includeFile(output,filename.c_str());
    output << "\n";

    output << "</PRE>\n";
    output << "<HR>\n";

    output << "</BODY>\n";
    output << "</HTML>\n";

    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Page producer mapping files. */

bool Browser::page_producerMappingFiles(const SessionManagement::SessionInfo& /*session*/,const Spine::HTTP::Request& /*theRequest*/,Spine::HTTP::Response& theResponse)
{
  try
  {
    ConfigurationFile configurationFile;
    configurationFile.readFile(mGridEngine->getConfigurationFileName());

    string_vec producerMappingFiles;
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.producerMappingFiles",producerMappingFiles);


    std::ostringstream output;

    output << "<HTML>\n";
    output << "<SCRIPT>\n";
    output << "function getPage(obj,frm,url)\n";
    output << "{\n";
    output << "  frm.location.href=url;\n";
    output << "}\n";
    output << "</SCRIPT>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=configuration\">Configuration</A> / ";
    output << "<HR>\n";
    output << "<H2>Producer mapping files</H2>\n";
    output << "<HR>\n";
    output << "<H3>Introduction</H3>\n";
    output << "<P>Producer mapping files are needed in order to make the new queries compatible with the older (newbase) queries. We do not ";
    output << "need these files if there are no compatibility requirements in place. </P>\n";

    output << "<P>The difficulty with the older queries is that the requested grid geometry and the level type is encoded into the producer name ";
    output << "(for example,'ecmwf_europe_surface'). In the new queries, same producers usually support multiple geometries and level types.";
    output << "In addition, it is quite common that there are no one-to-one mappings between old and new producers.\n";
    output << "It is more common that we need to do one-to-many mappings instead.</P>\n";

    output << "We need producer mapping files for the following purposes:\n";
    output << "<OL>\n";
    output << "  <LI>\n";
    output << "    <B>Mapping old (newbase) producers to new (Radon) producers, geometries and level types</B>\n";
    output << "      <P>Producer level mapping is used only if there are no better parameter level mappings available.\n";
    output << "      For example, the 'pal_scandinavia' producer is mapped to the producers 'SMARTMET' and 'SMARTMETMTA'.";
    output << "      However, this does not tell which producer supports the requested parameter and that's why the both";
    output << "      producers need to be queried. This might work, but not necessary as we like. That's because it is possible ";
    output << "      that the both producers have the same parameter (which might be counted differently).</P>";
    output << "  </LI>\n";
    output << "  <LI>\n";
    output << "    <B>Mapping old (newbase) parameters to correct new (Radon) producers</B>\n";
    output << "      <P>Usually all parameters should be mapped separately, because they might be found from different produces.\n";
    output << "      For example, the 'pal_scandinavia' producer has parameters 'Temperature' and 'PrecipitationType'. The first can be \n";
    output << "      found from the 'SMARTMET' producer, but the second is found from the 'SMARTMETMTA' producer. That's why they should have\n";
    output << "      own mappings.</P>\n";
    output << "  </LI>\n";
    output << "</OL>\n";
    output << "<HR>\n";
    output << "<H3>Files</H3>\n";
    output << "<P>The current installation contains the following producer mapping files:</P>\n";

    output << "<TABLE border=\"1\" width=\"100%\" style=\"font-size:12;\">\n";
    output << "<TR bgColor=\"#D0D0D0\">";
    output << "<TD>Filename</TD>";
    output << "</TR>";

    std::string fg = "#000000";
    std::string bg = "#FFFFFF";

    for (auto& producerMappingFile : producerMappingFiles)
    {
      const std::size_t hash = Fmi::hash(producerMappingFile);
      std::string hashStr = std::to_string(hash);
      {
        std::lock_guard<std::mutex> lock(browserFilenamesMutex);
        mFilenames.insert(std::pair<std::string,std::string>(hashStr,producerMappingFile));
      }

      fg = "#000000";
      bg = "#FFFFFF";
      output << "<TR style=\"background:" << bg << "; color:" << fg << ";\" onmouseout=\"this.style='background:" << bg <<"; color:" << fg << R"(;'" onmouseover="this.style='background:#FFFF00; color:#000000;';" onClick="getPage(this,parent,'/grid-admin?&target=grid-engine&page=producerMappingFile&filename=)" << hash << "');\" >\n";
      output << "<TD>"<< esc(producerMappingFile) << "</TD>";
      output << "</TR>";

    }

    output << "</TABLE>\n";
    output << "<HR>\n";
    output << "</BODY>\n";
    output << "</HTML>\n";


    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Page parameter mapping file. */

bool Browser::page_parameterMappingFile(const SessionManagement::SessionInfo& /*session*/,const Spine::HTTP::Request& theRequest,Spine::HTTP::Response& theResponse)
{
  try
  {
    std::ostringstream output;

    auto hashStr = theRequest.getParameter("filename");
    if (!hashStr)
      return false;

    std::string filename;
    {
      std::lock_guard<std::mutex> lock(browserFilenamesMutex);
      auto fname = mFilenames.find(*hashStr);
      if (fname == mFilenames.end())
        return false;
      filename = fname->second;
    }


    std::vector<std::vector<std::string>> records;
    readCsvFile(filename.c_str(),records);

    output << "<HTML>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=configuration\">Configuration</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=parameterMappingFiles\">Parameter mapping files</A> / ";
    output << "<HR>\n";
    output << "<H2>"<< esc(filename) << "</H2>\n";
    output << "<HR>\n";

    output << "<TABLE border=\"1\" width=\"100%\" style=\"font-size:12;\">\n";
    output << "<TR bgColor=\"#D0D0D0\">";
    output << "<TD>Line</TD>";
    output << "<TD>Producer</TD>";
    output << "<TD>Mapping name</TD>";
    output << "<TD>Parameter Id type</TD>";
    output << "<TD>Parameter Id</TD>";
    output << "<TD>Geometry Id</TD>";
    output << "<TD>Level Id type</TD>";
    output << "<TD>Level Id</TD>";
    output << "<TD>Level</TD>";
    output << "<TD>Area interpolation</TD>";
    output << "<TD>Time interpolation</TD>";
    output << "<TD>Level interpolation</TD>";
    output << "<TD>Group flags</TD>";
    output << "<TD>Search match</TD>";
    output << "<TD>Mapping function</TD>";
    output << "<TD>Reverse mapping function</TD>";
    output << "<TD>Default precision</TD>";
    output << "</TR>";

    uint c = 0;
    for (auto& record : records)
    {
      c++;
      output << "<TR>";
      output << "<TD>" << c << "</TD>";

      uint f = 0;
      for (auto field = record.begin(); field != record.end(); ++field)
      {
        f++;
        writeMappingField(output,f,*field);
      }
      output << "</TR>\n";
    }

    output << "</TABLE>\n";
    output << "<HR>\n";

    output << "</BODY>\n";
    output << "</HTML>\n";

    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Page parameter mapping files. */

bool Browser::page_parameterMappingFiles(const SessionManagement::SessionInfo& /*session*/,const Spine::HTTP::Request& /*theRequest*/,Spine::HTTP::Response& theResponse)
{
  try
  {
    ConfigurationFile configurationFile;
    configurationFile.readFile(mGridEngine->getConfigurationFileName());

    string_vec parameterMappingFiles;
    configurationFile.getAttributeValue("smartmet.engine.grid.query-server.mappingFiles",parameterMappingFiles);


    std::ostringstream output;

    output << "<HTML>\n";
    output << "<SCRIPT>\n";
    output << "function getPage(obj,frm,url)\n";
    output << "{\n";
    output << "  frm.location.href=url;\n";
    output << "}\n";
    output << "</SCRIPT>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=configuration\">Configuration</A> / ";
    output << "<HR>\n";
    output << "<H2>Parameter mapping files</H2>\n";
    output << "<HR>\n";
    output << "<H3>Introduction</H3>\n";
    output << "<P>\n";
    output << "All grid parameters are registered into the content database (= Redis) by using parameter identifiers.\n";
    output << "Usually all parameters are registered by using the same parameter identifier type (FMI-NAME, Newbase-name, Grib-Id, etc.) \n";
    output << "and the content database is optimized for using this identifier type in its queries.\n";
    output << "If we want to use other parameter identifier types in our queries, we have to define parameter mapping files for them.\n";
    output << "On the other hand if we do not need other parameter identifiers, then we do not need so many mapping files.\n";
    output << "</P>\n";

    output << "We need parameter mapping files for the following purposes:\n";
    output << "<OL>\n";
    output << "  <LI>\n";
    output << "    <B>Defining other parameter identifiers (like newbase names) that can be used in the queries</B>\n";
    output << "      <P>For example, if the content database uses FMI-NAME as the primary parameter identifier type, but we want to use newbase";
    output << "      parameter names instead, then we have to define parameter mappings for all newbase names that we want to use.</P>";
    output << "  </LI>\n";
    output << "  <LI>\n";
    output << "    <B>Defining parameter value conversions for the queries </B>\n";
    output << "      <P>It is good to realize that some parameter mappings require that parameter values are converted during";
    output << "      the query. For example, the newbase parameter 'Temperature' (Celsius) is usually mapped to FMI-parameter 'T-K' (Kelvin), ";
    output << "      which means that the parameter values need to be converted from Kelvin to Celsius. In this case the conversion function ";
    output << "      is defined in the current mapping.</P>\n";

    output << "      <P>The current mapping contains also the reverse conversion function. This function is used ";
    output << "      when the query is requesting isolines/isobands with specific values. In this case the requested Celsius values are converted ";
    output << "      to Kelvins, before isolines/isobands are counted from the grid. This is faster than converting the whole grid to Celcius.</P>";
    output << "  </LI>\n";
    output << "  <LI>\n";
    output << "    <B>Defining parameter search orders for the queries</B>\n";
    output << "      <P>It is quite common that queries do not exactly identify parameters that they are requesting. For example, they do not";
    output << "      necessary define which geometry, level type or level should be used. In this case, the first mapping of the requested parameter ";
    output << "       which 'search type' field has value 'E' is selected. So, the order of the mappings is significant in these cases.</P>";
    output << "  </LI>\n";
    output << "  <LI>\n";
    output << "    <B>Defining additional query information</B>\n";
    output << "      <P>It is qood to realize that there is also mapping file for FMI-NAME parameters in spite of that the content database uses ";
    output << "      usually this parameter identifier type as the primary parameter identifier. In this case the mappings are needed for defining ";
    output << "      additional information for the queries. By additional information, we mean the following fields:</P>";
    output << "      <OL>\n";
    output << "        <LI>Area interpolation method</LI>\n";
    output << "        <LI>Time interpolation method</LI>\n";
    output << "        <LI>Level interpolation method</LI>\n";
    output << "        <LI>Group flags (used for identifying climatological parameters)</LI>\n";
    output << "        <LI>Default precision</LI>\n";
    output << "      </OL></P>\n";
    output << "  </LI>\n";
    output << "  <LI>\n";
    output << "    <B>Defining missing parameter mappings automatically</B>\n";
    output << "      <P>New parameters are added continuously into the content database. However, they cannot be queried if there are no mappings ";
    output << "      in place. That's why the system creates automatically temporary mappings for such parameters. Usually these mappings can be ";
    output << "      found from '*_auto.csv' files. These mappings are not necessary correct and that's why they need to be checked manually and ";
    output << "      moved into permanent mapping files.</P>";
    output << "  </LI>\n";
    output << "</OL>\n";

    output << "<HR>\n";
    output << "<H3>Files</H3>\n";
    output << "<P>The current installation contains the following parameter mapping files:</P>\n";

    output << "<TABLE border=\"1\" width=\"100%\" style=\"font-size:12;\">\n";
    output << "<TR bgColor=\"#D0D0D0\">";
    output << "<TD>Filename</TD>";
    output << "</TR>";

    std::string fg = "#000000";
    std::string bg = "#FFFFFF";

    for (auto& parameterMappingFile : parameterMappingFiles)
    {
      const std::size_t hash = Fmi::hash(parameterMappingFile);
      std::string hashStr = std::to_string(hash);
      {
        std::lock_guard<std::mutex> lock(browserFilenamesMutex);
        mFilenames.insert(std::pair<std::string,std::string>(hashStr,parameterMappingFile));
      }

      fg = "#000000";
      bg = "#FFFFFF";
      output << "<TR style=\"background:" << bg << "; color:" << fg << ";\" onmouseout=\"this.style='background:" << bg <<"; color:" << fg << R"(;'" onmouseover="this.style='background:#FFFF00; color:#000000;';" onClick="getPage(this,parent,'/grid-admin?&target=grid-engine&page=parameterMappingFile&filename=)" << hash << "');\" >\n";
      output << "<TD>"<< esc(parameterMappingFile) << "</TD>";
      output << "</TR>";

    }

    output << "</TABLE>\n";
    output << "<HR>\n";
    output << "</BODY>\n";
    output << "</HTML>\n";


    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Page producer file. */

bool Browser::page_producerFile(const SessionManagement::SessionInfo& /*session*/,const Spine::HTTP::Request& /*theRequest*/,Spine::HTTP::Response& theResponse)
{
  try
  {
    std::ostringstream output;

    output << "<HTML>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=configuration\">Configuration</A> / ";
    output << "<HR>\n";
    output << "<H2>Producer search file</H2>\n";
    output << "<HR>\n";
    output << "<H3>Introduction</H3>\n";
    output << "<P>The producer search file has two purposes : </P>\n";
    output << "<OL>\n";
    output << "  <LI>\n";
    output << "    <B>Defining producers and geometries that can be searched</B>\n";
    output << "      <P>If the requested producer and geometry are not in the list, then the query returns nothing.</P>";
    output << "  </LI>\n";
    output << "  <LI>\n";
    output << "    <B>Defining the search order</B>\n";
    output << "      <P>The producer search file defines the search order in the case where no producers are given in ";
    output << "      the query. In this case, the first producer where the search location is inside the current geometry, is selected.</P>\n";
    output << "  </LI>\n";
    output << "</OL>\n";
    output << "<HR>\n";
    output << "<H3>File (" << esc(mGridEngine->getProducerFileName()) << ")</H3>\n";

    output << "<PRE style=\"background-color: #F0F0F0;\">\n";

    output << "\n";
    includeFile(output,mGridEngine->getProducerFileName().c_str());
    output << "\n";

    output << "</PRE>\n";
    output << "<HR>\n";

    output << "</BODY>\n";
    output << "</HTML>\n";

    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}





/*! \brief Engine: Page configuration file. */

bool Browser::page_configurationFile(const SessionManagement::SessionInfo& /*session*/,const Spine::HTTP::Request& /*theRequest*/,Spine::HTTP::Response& theResponse)
{
  try
  {
    std::ostringstream output;

    output << "<HTML>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=configuration\">Configuration</A> / ";
    output << "<HR>\n";
    output << "<H2>Configuration file (" << esc(mGridEngine->getConfigurationFileName()) << ")</H2>\n";
    output << "<HR>\n";

    output << "<PRE style=\"background-color: #F0F0F0;\">\n";

    output << "\n";
    includeFile(output,mGridEngine->getConfigurationFileName().c_str());
    output << "\n";

    output << "</pre>\n";
    output << "<HR>\n";

    output << "</BODY>\n";
    output << "</HTML>\n";

    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}





/*! \brief Engine: Page content server processing log. */

bool Browser::page_contentServer_processingLog(SessionManagement::SessionInfo& session,const Spine::HTTP::Request& theRequest,Spine::HTTP::Response& theResponse)
{
  try
  {
    std::ostringstream output;

    Log *log = nullptr;
    std::string filename;

    auto cs = mGridEngine->getContentServer_sptr();
    if (cs)
    {
      log = cs->getProcessingLog();
      if (log)
        filename = log->getFileName();
    }

    uint mode = 0;
    auto modeStr = theRequest.getParameter("mode");
    if (modeStr)
      mode = toInt32(modeStr->c_str());

    output << "<HTML>\n";
    output << "<SCRIPT>\n";
    output << "function getPage(obj,frm,url)\n";
    output << "{\n";
    output << "  frm.location.href=url;\n";
    output << "}\n";
    output << "</SCRIPT>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=contentServer\">Content Server</A> / ";
    output << "<HR>\n";
    output << "<H2>Content Server: Processing log</H2>\n";

    if ((mFlags & Flags::logModificationEnabled)  && log && session.mUserInfo.isUserGroupMember("grid-admin"))
    {
      switch (mode)
      {
        case MODE_LOG_DISABLE:
          log->disable();
          break;

        case MODE_LOG_ENABLE:
          log->enable();
          break;

        case MODE_LOG_CLEAR:
          log->clear();
          break;
        default:
          break;
      }

      std::string bg = "#C0C0C0";
      std::string p1 = R"(<TD width="150" height="25" align="center" style="background:)" + bg + ";\" onmouseout=\"this.style='background:" + bg + R"(;'" onmouseover="this.style='background:#0000FF; color:#FFFFFF';" onClick="getPage(this,parent,'/grid-admin?mode=)";

      output << "<HR>\n";
      output << "<TABLE style=\"font-size:12;\">\n";
      output << "<TR>\n";
      if (log->isEnabled())
      {
        output << p1 << MODE_NONE << "');\" >Refresh</TD>\n";
        output << p1 << MODE_LOG_DISABLE << "');\" >Disable</TD>\n";
      }
      else
        output << p1 << MODE_LOG_ENABLE << "');\" >Enable</TD>\n";

      output << p1 << MODE_LOG_CLEAR << "');\" >Clear</TD>\n";
      output << "</TR>\n";
      output << "</TABLE>\n";
    }


    output << "<HR>\n";
    output << "<H3>File (" << esc(filename) << ")</H3>\n";

    output << "<PRE style=\"background-color: #F0F0F0;\">\n";

    output << "\n";

    if (filename > " ")
    {
      std::vector<std::string> lines;
      try
      {
        readEofLines(filename.c_str(),100,lines);
      }
      catch (...)
      {
      }
      for (auto& line : lines)
        output << esc(line) << "\n";

      //includeFile(output,filename.c_str());
    }

    output << "\n";

    output << "</PRE>\n";
    output << "<HR>\n";

    output << "</BODY>\n";
    output << "</HTML>\n";

    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}





/*! \brief Engine: Page content server debug log. */

bool Browser::page_contentServer_debugLog(SessionManagement::SessionInfo& session,const Spine::HTTP::Request& theRequest,Spine::HTTP::Response& theResponse)
{
  try
  {
    std::ostringstream output;

    Log *log = nullptr;
    std::string filename;

    auto cs = mGridEngine->getContentServer_sptr();
    if (cs)
    {
      log = cs->getDebugLog();
      if (log)
        filename = log->getFileName();
    }

    uint mode = 0;
    auto modeStr = theRequest.getParameter("mode");
    if (modeStr)
      mode = toInt32(modeStr->c_str());

    output << "<HTML>\n";
    output << "<SCRIPT>\n";
    output << "function getPage(obj,frm,url)\n";
    output << "{\n";
    output << "  frm.location.href=url;\n";
    output << "}\n";
    output << "</SCRIPT>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=contentServer\">Content Server</A> / ";
    output << "<HR>\n";
    output << "<H2>Content Server: Debug log</H2>\n";

    if ((mFlags & Flags::logModificationEnabled)  && log && session.mUserInfo.isUserGroupMember("grid-admin"))
    {
      switch (mode)
      {
        case MODE_LOG_DISABLE:
          log->disable();
          break;

        case MODE_LOG_ENABLE:
          log->enable();
          break;

        case MODE_LOG_CLEAR:
          log->clear();
          break;
        default:
          break;
      }

      std::string bg = "#C0C0C0";
      std::string p1 = R"(<TD width="150" height="25" align="center" style="background:)" + bg + ";\" onmouseout=\"this.style='background:" + bg + R"(;'" onmouseover="this.style='background:#0000FF; color:#FFFFFF';" onClick="getPage(this,parent,'/grid-admin?mode=)";

      output << "<HR>\n";
      output << "<TABLE style=\"font-size:12;\">\n";
      output << "<TR>\n";
      if (log->isEnabled())
      {
        output << p1 << MODE_NONE << "');\" >Refresh</TD>\n";
        output << p1 << MODE_LOG_DISABLE << "');\" >Disable</TD>\n";
      }
      else
        output << p1 << MODE_LOG_ENABLE << "');\" >Enable</TD>\n";

      output << p1 << MODE_LOG_CLEAR << "');\" >Clear</TD>\n";
      output << "</TR>\n";
      output << "</TABLE>\n";
    }


    output << "<HR>\n";
    output << "<H3>File (" << esc(filename) << ")</H3>\n";

    output << "<PRE style=\"background-color: #F0F0F0;\">\n";

    output << "\n";

    if (filename > " ")
    {
      std::vector<std::string> lines;
      try
      {
        readEofLines(filename.c_str(),10000,lines);
      }
      catch (...)
      {
      }
      for (auto it=lines.rbegin(); it!=lines.rend();++it)
        output << esc(*it) << "\n";

      //includeFile(output,filename.c_str());
    }

    output << "\n";

    output << "</PRE>\n";
    output << "<HR>\n";

    output << "</BODY>\n";
    output << "</HTML>\n";

    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}





/*! \brief Engine: Page data server processing log. */

bool Browser::page_dataServer_processingLog(SessionManagement::SessionInfo& session,const Spine::HTTP::Request& theRequest,Spine::HTTP::Response& theResponse)
{
  try
  {
    std::ostringstream output;

    Log *log = nullptr;
    std::string filename;

    auto cs = mGridEngine->getDataServer_sptr();
    if (cs)
    {
      log = cs->getProcessingLog();
      if (log)
        filename = log->getFileName();
    }

    uint mode = 0;
    auto modeStr = theRequest.getParameter("mode");
    if (modeStr)
      mode = toInt32(modeStr->c_str());

    output << "<HTML>\n";
    output << "<SCRIPT>\n";
    output << "function getPage(obj,frm,url)\n";
    output << "{\n";
    output << "  frm.location.href=url;\n";
    output << "}\n";
    output << "</SCRIPT>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=dataServer\">Data Server</A> / ";
    output << "<HR>\n";
    output << "<H2>Data Server: Processing log</H2>\n";

    if ((mFlags & Flags::logModificationEnabled)  && log && session.mUserInfo.isUserGroupMember("grid-admin"))
    {
      switch (mode)
      {
        case MODE_LOG_DISABLE:
          log->disable();
          break;

        case MODE_LOG_ENABLE:
          log->enable();
          break;

        case MODE_LOG_CLEAR:
          log->clear();
          break;
        default:
          break;
      }

      std::string bg = "#C0C0C0";
      std::string p1 = R"(<TD width="150" height="25" align="center" style="background:)" + bg + ";\" onmouseout=\"this.style='background:" + bg + R"(;'" onmouseover="this.style='background:#0000FF; color:#FFFFFF';" onClick="getPage(this,parent,'/grid-admin?mode=)";

      output << "<HR>\n";
      output << "<TABLE style=\"font-size:12;\">\n";
      output << "<TR>\n";
      if (log->isEnabled())
      {
        output << p1 << MODE_NONE << "');\" >Refresh</TD>\n";
        output << p1 << MODE_LOG_DISABLE << "');\" >Disable</TD>\n";
      }
      else
        output << p1 << MODE_LOG_ENABLE << "');\" >Enable</TD>\n";

      output << p1 << MODE_LOG_CLEAR << "');\" >Clear</TD>\n";
      output << "</TR>\n";
      output << "</TABLE>\n";
    }


    output << "<HR>\n";
    output << "<H3>File (" << esc(filename) << ")</H3>\n";

    output << "<PRE style=\"background-color: #F0F0F0;\">\n";

    output << "\n";

    if (filename > " ")
    {
      std::vector<std::string> lines;
      try
      {
        readEofLines(filename.c_str(),100,lines);
      }
      catch (...)
      {
      }
      for (auto& line : lines)
        output << esc(line) << "\n";

      //includeFile(output,filename.c_str());
    }

    output << "\n";

    output << "</PRE>\n";
    output << "<HR>\n";

    output << "</BODY>\n";
    output << "</HTML>\n";

    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}





/*! \brief Engine: Page data server debug log. */

bool Browser::page_dataServer_debugLog(SessionManagement::SessionInfo& session,const Spine::HTTP::Request& theRequest,Spine::HTTP::Response& theResponse)
{
  try
  {
    std::ostringstream output;

    Log *log = nullptr;
    std::string filename;

    auto cs = mGridEngine->getDataServer_sptr();
    if (cs)
    {
      log = cs->getDebugLog();
      if (log)
        filename = log->getFileName();
    }

    uint mode = 0;
    auto modeStr = theRequest.getParameter("mode");
    if (modeStr)
      mode = toInt32(modeStr->c_str());

    output << "<HTML>\n";
    output << "<SCRIPT>\n";
    output << "function getPage(obj,frm,url)\n";
    output << "{\n";
    output << "  frm.location.href=url;\n";
    output << "}\n";
    output << "</SCRIPT>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=dataServer\">Data Server</A> / ";
    output << "<HR>\n";
    output << "<H2>Data Server: Debug log</H2>\n";

    if ((mFlags & Flags::logModificationEnabled)  && log && session.mUserInfo.isUserGroupMember("grid-admin"))
    {
      switch (mode)
      {
        case MODE_LOG_DISABLE:
          log->disable();
          break;

        case MODE_LOG_ENABLE:
          log->enable();
          break;

        case MODE_LOG_CLEAR:
          log->clear();
          break;
        default:
          break;
      }

      std::string bg = "#C0C0C0";
      std::string p1 = R"(<TD width="150" height="25" align="center" style="background:)" + bg + ";\" onmouseout=\"this.style='background:" + bg + R"(;'" onmouseover="this.style='background:#0000FF; color:#FFFFFF';" onClick="getPage(this,parent,'/grid-admin?mode=)";

      output << "<HR>\n";
      output << "<TABLE style=\"font-size:12;\">\n";
      output << "<TR>\n";
      if (log->isEnabled())
      {
        output << p1 << MODE_NONE << "');\" >Refresh</TD>\n";
        output << p1 << MODE_LOG_DISABLE << "');\" >Disable</TD>\n";
      }
      else
        output << p1 << MODE_LOG_ENABLE << "');\" >Enable</TD>\n";

      output << p1 << MODE_LOG_CLEAR << "');\" >Clear</TD>\n";
      output << "</TR>\n";
      output << "</TABLE>\n";
    }


    output << "<HR>\n";
    output << "<H3>File (" << esc(filename) << ")</H3>\n";

    output << "<PRE style=\"background-color: #F0F0F0;\">\n";

    output << "\n";

    if (filename > " ")
    {
      std::vector<std::string> lines;
      try
      {
        readEofLines(filename.c_str(),10000,lines);
      }
      catch (...)
      {
      }
      for (auto it=lines.rbegin(); it!=lines.rend();++it)
        output << esc(*it) << "\n";

      //includeFile(output,filename.c_str());
    }

    output << "\n";

    output << "</PRE>\n";
    output << "<HR>\n";

    output << "</BODY>\n";
    output << "</HTML>\n";

    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}





/*! \brief Engine: Page query server processing log. */

bool Browser::page_queryServer_processingLog(SessionManagement::SessionInfo& session,const Spine::HTTP::Request& theRequest,Spine::HTTP::Response& theResponse)
{
  try
  {
    std::ostringstream output;

    Log *log = nullptr;
    std::string filename;

    auto cs = mGridEngine->getQueryServer_sptr();
    if (cs)
    {
      log = cs->getProcessingLog();
      if (log)
        filename = log->getFileName();
    }

    uint mode = 0;
    auto modeStr = theRequest.getParameter("mode");
    if (modeStr)
      mode = toInt32(modeStr->c_str());

    output << "<HTML>\n";
    output << "<SCRIPT>\n";
    output << "function getPage(obj,frm,url)\n";
    output << "{\n";
    output << "  frm.location.href=url;\n";
    output << "}\n";
    output << "</SCRIPT>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=queryServer\">Query Server</A> / ";
    output << "<HR>\n";
    output << "<H2>Query Server: Processing log</H2>\n";

    if ((mFlags & Flags::logModificationEnabled)  && log && session.mUserInfo.isUserGroupMember("grid-admin"))
    {
      switch (mode)
      {
        case MODE_LOG_DISABLE:
          log->disable();
          break;

        case MODE_LOG_ENABLE:
          log->enable();
          break;

        case MODE_LOG_CLEAR:
          log->clear();
          break;
        default:
          break;
      }

      std::string bg = "#C0C0C0";
      std::string p1 = R"(<TD width="150" height="25" align="center" style="background:)" + bg + ";\" onmouseout=\"this.style='background:" + bg + R"(;'" onmouseover="this.style='background:#0000FF; color:#FFFFFF';" onClick="getPage(this,parent,'/grid-admin?mode=)";

      output << "<HR>\n";
      output << "<TABLE style=\"font-size:12;\">\n";
      output << "<TR>\n";
      if (log->isEnabled())
      {
        output << p1 << MODE_NONE << "');\" >Refresh</TD>\n";
        output << p1 << MODE_LOG_DISABLE << "');\" >Disable</TD>\n";
      }
      else
        output << p1 << MODE_LOG_ENABLE << "');\" >Enable</TD>\n";

      output << p1 << MODE_LOG_CLEAR << "');\" >Clear</TD>\n";
      output << "</TR>\n";
      output << "</TABLE>\n";
    }


    output << "<HR>\n";
    output << "<H3>File (" << esc(filename) << ")</H3>\n";

    output << "<PRE style=\"background-color: #F0F0F0;\">\n";

    output << "\n";

    if (filename > " ")
    {
      std::vector<std::string> lines;
      try
      {
        readEofLines(filename.c_str(),100,lines);
      }
      catch (...)
      {
      }
      for (auto& line : lines)
        output << esc(line) << "\n";

      //includeFile(output,filename.c_str());
    }

    output << "\n";

    output << "</PRE>\n";
    output << "<HR>\n";

    output << "</BODY>\n";
    output << "</HTML>\n";

    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}





/*! \brief Engine: Page query server debug log. */

bool Browser::page_queryServer_debugLog(SessionManagement::SessionInfo& session,const Spine::HTTP::Request& theRequest,Spine::HTTP::Response& theResponse)
{
  try
  {
    std::ostringstream output;

    Log *log = nullptr;
    std::string filename;

    auto cs = mGridEngine->getQueryServer_sptr();
    if (cs)
    {
      log = cs->getDebugLog();
      if (log)
        filename = log->getFileName();
    }

    uint mode = 0;
    auto modeStr = theRequest.getParameter("mode");
    if (modeStr)
      mode = toInt32(modeStr->c_str());

    output << "<HTML>\n";
    output << "<SCRIPT>\n";
    output << "function getPage(obj,frm,url)\n";
    output << "{\n";
    output << "  frm.location.href=url;\n";
    output << "}\n";
    output << "</SCRIPT>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=queryServer\">Query Server</A> / ";
    output << "<HR>\n";
    output << "<H2>Query Server: Debug log</H2>\n";

    if ((mFlags & Flags::logModificationEnabled)  && log && session.mUserInfo.isUserGroupMember("grid-admin"))
    {
      switch (mode)
      {
        case MODE_LOG_DISABLE:
          log->disable();
          break;

        case MODE_LOG_ENABLE:
          log->enable();
          break;

        case MODE_LOG_CLEAR:
          log->clear();
          break;
        default:
          break;
      }

      std::string bg = "#C0C0C0";
      std::string p1 = R"(<TD width="150" height="25" align="center" style="background:)" + bg + ";\" onmouseout=\"this.style='background:" + bg + R"(;'" onmouseover="this.style='background:#0000FF; color:#FFFFFF';" onClick="getPage(this,parent,'/grid-admin?mode=)";

      output << "<HR>\n";
      output << "<TABLE style=\"font-size:12;\">\n";
      output << "<TR>\n";
      if (log->isEnabled())
      {
        output << p1 << MODE_NONE << "');\" >Refresh</TD>\n";
        output << p1 << MODE_LOG_DISABLE << "');\" >Disable</TD>\n";
      }
      else
        output << p1 << MODE_LOG_ENABLE << "');\" >Enable</TD>\n";

      output << p1 << MODE_LOG_CLEAR << "');\" >Clear</TD>\n";
      output << "</TR>\n";
      output << "</TABLE>\n";
    }


    output << "<HR>\n";
    output << "<H3>File (" << esc(filename) << ")</H3>\n";

    output << "<PRE style=\"background-color: #F0F0F0;\">\n";

    output << "\n";

    if (filename > " ")
    {
      std::vector<std::string> lines;
      try
      {
        readEofLines(filename.c_str(),10000,lines);
      }
      catch (...)
      {
      }
      for (auto it=lines.rbegin(); it!=lines.rend();++it)
        output << esc(*it) << "\n";

      //includeFile(output,filename.c_str());
    }

    output << "\n";

    output << "</PRE>\n";
    output << "<HR>\n";

    output << "</BODY>\n";
    output << "</HTML>\n";

    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}





/*! \brief Engine: Page configuration. */

bool Browser::page_configuration(const SessionManagement::SessionInfo& /*session*/,const Spine::HTTP::Request& /*theRequest*/,Spine::HTTP::Response& theResponse)
{
  try
  {
    std::ostringstream output;

    output << "<HTML>\n";
    output << "<BODY style=\"font-size:12;\">\n";
    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<HR>\n";
    output << "<H2>Configuration</H2>\n";
    output << "<HR>\n";
    output << "            <OL>\n";
    output << "              <LI>";
    output << "                <A href=\"/grid-admin?&target=grid-engine&page=configurationFile\">Configuration file</A>";
    output << "              </LI>";
    output << "              <LI>";
    output << "                <A href=\"/grid-admin?&target=grid-engine&page=parameterMappingFiles\">Parameter mapping files</A>";
    output << "              </LI>";
    output << "              <LI>";
    output << "                <A href=\"/grid-admin?&target=grid-engine&page=producerMappingFiles\">Producer mapping files</A>";
    output << "              </LI>";
    output << "              <LI>";
    output << "                <A href=\"/grid-admin?&target=grid-engine&page=parameterAliasFiles\">Parameter alias files</A>";
    output << "              </LI>";
    output << "              <LI>";
    output << "                <A href=\"/grid-admin?&target=grid-engine&page=luaFiles\">LUA files</A>";
    output << "              </LI>";
    output << "              <LI>";
    output << "                <A href=\"/grid-admin?&target=grid-engine&page=producerFile\">Producer search file</A>";
    output << "              </LI>";
    output << "            </OL>\n";
    output << "<HR>\n";
    output << "</BODY>\n";
    output << "</HTML>\n";


    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Page state information. */

bool Browser::page_stateInformation(const SessionManagement::SessionInfo& /*session*/,const Spine::HTTP::Request& /*theRequest*/,Spine::HTTP::Response& theResponse)
{
  try
  {

    std::shared_ptr<T::AttributeNode> gridEngineAttributes(new T::AttributeNode("Grid-Engine"));
    mGridEngine->getStateAttributes(gridEngineAttributes);

    std::ostringstream output;

    output << "<HTML>\n";
    output << "<BODY style=\"font-size:12;\">\n";
    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<A href=\"grid-admin?target=grid-engine&page=start\">Grid Engine</A> / ";
    output << "<HR>\n";
    output << "<H2>State Information</H2>\n";
    output << "<HR>\n";
    output << "<PRE>\n";

    gridEngineAttributes->print(output,0,0);

    output << "</PRE>\n";
    output << "<HR>\n";
    output << "</BODY>\n";
    output << "</HTML>\n";


    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}




/*! \brief Engine: Page start. */

bool Browser::page_start(const SessionManagement::SessionInfo& session,const Spine::HTTP::Request& /*theRequest*/,Spine::HTTP::Response& theResponse)
{
  try
  {
    std::ostringstream output;

    output << "<HTML>\n";
    output << "<BODY style=\"font-size:12;\">\n";
    output << "<HR>\n";
    output << "<A href=\"grid-admin?target=grid-admin&page=start\">SmartMet Server</A> / ";
    output << "<A href=\"grid-admin?target=grid-admin&page=engines\">Engines</A> / ";
    output << "<HR>\n";
    output << "<H2>Grid Engine</H2>\n";
    output << "<HR>\n";
    browserContent(session,output);
    output << "<HR>\n";
    output << "</BODY>\n";
    output << "</HTML>\n";


    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}





/*! \brief Engine: Browser content. */

void Browser::browserContent(const SessionManagement::SessionInfo& /*session*/,std::ostringstream& output)
{
  try
  {
    auto contentSources = mGridEngine->getContentSources();

    output << "        <OL>\n";
    output << "          <LI>";
    output << "            <H4><A href=\"/grid-admin?&target=grid-engine&page=configuration\">Configuration</A></H4>";
    output << "            <OL>\n";
    output << "              <LI>";
    output << "                <A href=\"/grid-admin?&target=grid-engine&page=configurationFile\">Configuration file</A>";
    output << "              </LI>";
    output << "              <LI>";
    output << "                <A href=\"/grid-admin?&target=grid-engine&page=parameterMappingFiles\">Parameter mapping files</A>";
    output << "              </LI>";
    output << "              <LI>";
    output << "                <A href=\"/grid-admin?&target=grid-engine&page=producerMappingFiles\">Producer mapping files</A>";
    output << "              </LI>";
    output << "              <LI>";
    output << "                <A href=\"/grid-admin?&target=grid-engine&page=parameterAliasFiles\">Parameter alias files</A>";
    output << "              </LI>";
    output << "              <LI>";
    output << "                <A href=\"/grid-admin?&target=grid-engine&page=luaFiles\">LUA files</A>";
    output << "              </LI>";
    output << "              <LI>";
    output << "                <A href=\"/grid-admin?&target=grid-engine&page=producerFile\">Producer search file</A>";
    output << "              </LI>";
    output << "            </OL>\n";
    output << "          </LI>";
    output << "          <LI>";
    output << "            <H4><A href=\"/grid-admin?&target=grid-engine&page=stateInformation\">StateInformation</A></H4>";
    output << "          </LI>";
    output << "          <LI>";
    output << "            <H4><A href=\"/grid-admin?&target=grid-engine&page=contentServer\">Content Server</A></H4>";
    output << "            <OL>\n";
    output << "              <LI>";
    output << "                <H4><A href=\"/grid-admin?&target=grid-engine&page=contentInformation\">Content Information</A></H4>";
    output << "                <OL>\n";
    output << "                  <LI>";
    output << "                    Content storages";
    output << "                    <OL>\n";

    uint idx = 0;
    for (auto& contentSource : contentSources)
    {
      std::string sourceStr = contentSource.mType + " " + std::to_string(idx);
      if (contentSource.mType == "redis")
        sourceStr = "Redis:" + contentSource.mRedisAddress + ":" + std::to_string(contentSource.mRedisPort) + ":" + contentSource.mRedisTablePrefix;

      output << "                      <LI>";
      output << "                        <A href=\"/grid-admin?&target=grid-engine&page=producers&startProducerIndex=0&source=" << esc(sourceStr) << "&sourceIdx=" << idx << "\">" << esc(sourceStr) << "</A>\n";
      output << "                      </LI>";
      idx++;
    }
    output << "                    </OL>\n";
    output << "                  </LI>";
    output << "                  <LI>";
    output << "                    <A href=\"/grid-admin?&target=grid-engine&page=producers&startProducerIndex=0&source=cache\">Cached content information (Grid Engine)</A>";
    output << "                  </LI>";
    output << "                </OL>\n";
    output << "              </LI>";
    output << "              <LI>";
    output << "                <H4>Logs</H4>";
    output << "                <OL>\n";
    output << "                  <LI>";
    output << "                    <A href=\"/grid-admin?&target=grid-engine&page=contentServer_processingLog\">Processing log</A>";
    output << "                  </LI>";
    output << "                  <LI>";
    output << "                    <A href=\"/grid-admin?&target=grid-engine&page=contentServer_debugLog\">Debug log</A>";
    output << "                  </LI>";
    output << "                </OL>\n";
    output << "              </LI>";
    output << "            </OL>\n";
    output << "          </LI>";
    output << "          <LI>";
    output << "            <H4><A href=\"/grid-admin?&target=grid-engine&page=dataServer\">Data Server</A></H4>";
    output << "            <OL>\n";
    output << "              <LI>";
    output << "                <H4>Logs</H4>";
    output << "                <OL>\n";
    output << "                  <LI>";
    output << "                    <A href=\"/grid-admin?&target=grid-engine&page=dataServer_processingLog\">Processing log</A>";
    output << "                  </LI>";
    output << "                  <LI>";
    output << "                    <A href=\"/grid-admin?&target=grid-engine&page=dataServer_debugLog\">Debug log</A>";
    output << "                  </LI>";
    output << "                 </OL>\n";
    output << "              </LI>";
    output << "            </OL>\n";
    output << "          </LI>";
    output << "          <LI>";
    output << "            <H4><A href=\"/grid-admin?&target=grid-engine&page=queryServer\">Query Server</A></H4>";
    output << "            <OL>\n";
    output << "              <LI>";
    output << "                <H4>Logs</H4>";
    output << "                <OL>\n";
    output << "                  <LI>";
    output << "                    <A href=\"/grid-admin?&target=grid-engine&page=queryServer_processingLog\">Processing log</A>";
    output << "                  </LI>";
    output << "                  <LI>";
    output << "                    <A href=\"/grid-admin?&target=grid-engine&page=queryServer_debugLog\">Debug log</A>";
    output << "                  </LI>";
    output << "                </OL>\n";
    output << "              </LI>";
    output << "            </OL>\n";
    output << "          </LI>";
    output << "        </OL>\n";
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}





/*! \brief Engine: Request handler. */

bool Browser::requestHandler(SessionManagement::SessionInfo& session,const Spine::HTTP::Request& theRequest,Spine::HTTP::Response& theResponse)
{
  try
  {
    updateSessionParameters(session,theRequest,theResponse);

    std::string page = "start";
    session.getAttribute("grid-admin","page",page);


    using ConstPageHandler = bool (Browser::*)(const SessionManagement::SessionInfo&,const Spine::HTTP::Request&,Spine::HTTP::Response&);
    using PageHandler = bool (Browser::*)(SessionManagement::SessionInfo&,const Spine::HTTP::Request&,Spine::HTTP::Response&);

    static const std::map<std::string,ConstPageHandler> constPageHandlers = {
      {"start",&Browser::page_start},
      {"configuration",&Browser::page_configuration},
      {"configurationFile",&Browser::page_configurationFile},
      {"producerFile",&Browser::page_producerFile},
      {"parameterMappingFiles",&Browser::page_parameterMappingFiles},
      {"parameterMappingFile",&Browser::page_parameterMappingFile},
      {"parameterAliasFiles",&Browser::page_parameterAliasFiles},
      {"parameterAliasFile",&Browser::page_parameterAliasFile},
      {"producerMappingFiles",&Browser::page_producerMappingFiles},
      {"producerMappingFile",&Browser::page_producerMappingFile},
      {"luaFiles",&Browser::page_luaFiles},
      {"luaFile",&Browser::page_luaFile},
      {"contentServer",&Browser::page_contentServer},
      {"contentInformation",&Browser::page_contentInformation},
      {"stateInformation",&Browser::page_stateInformation},
      {"dataServer",&Browser::page_dataServer},
      {"queryServer",&Browser::page_queryServer}
    };

    static const std::map<std::string,PageHandler> pageHandlers = {
      {"producers",&Browser::page_producers},
      {"generations",&Browser::page_generations},
      {"files",&Browser::page_files},
      {"contentList",&Browser::page_contentList},
      {"contentServer_processingLog",&Browser::page_contentServer_processingLog},
      {"contentServer_debugLog",&Browser::page_contentServer_debugLog},
      {"dataServer_processingLog",&Browser::page_dataServer_processingLog},
      {"dataServer_debugLog",&Browser::page_dataServer_debugLog},
      {"queryServer_processingLog",&Browser::page_queryServer_processingLog},
      {"queryServer_debugLog",&Browser::page_queryServer_debugLog}
    };

    auto constHandler = constPageHandlers.find(page);
    if (constHandler != constPageHandlers.end())
      return (this->*(constHandler->second))(session,theRequest,theResponse);

    auto handler = pageHandlers.find(page);
    if (handler != pageHandlers.end())
      return (this->*(handler->second))(session,theRequest,theResponse);

    std::ostringstream output;

    output << "<HTML>\n";
    output << "<BODY style=\"font-size:12;\">\n";

    output << "Unknown page : (" << esc(page) << ")\n";
    output << "</BODY>\n";
    output << "</HTML>\n";


    theResponse.setContent(output.str());
    theResponse.setHeader("Content-Type", "text/html; charset=UTF-8");

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Operation failed!", nullptr);
  }
}



}  // namespace Grid
}  // namespace Engine
}  // namespace SmartMet

// ======================================================================
