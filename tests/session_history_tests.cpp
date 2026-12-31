#include <format>
#include "NativeFixture.h"
#include <iiFileProviderNativeDevice.h>
#include <PathInfo.h>
#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiFileProviderNative.h>
#include <FileOperations.h>
#include <string>
#include <set>
#include <filesystem>
#include <AgentFiles.h>
#include <RequestId.h>
#include "native_link.h"
#include <iiMultimodalAgent/agent/SessionHistory.h>
#include <iiMultimodalAgent/agent/SessionStore.h>
#include <iiFileProviderPresentation.h>
#include "EventWait.h"
#include <chrono>
using namespace iiLocalLLM; using namespace iiMultimodalAgent;
namespace a=iiMultimodalAgent::agent;
namespace {
struct Fixture {
    agent_ctest::Workspace root;
    std::string work=root.join("work"),other=root.join("other"),directory=root.join("sessions");
    a::SessionStore store{directory};std::string viewer;
    Fixture(){iiFileProvider::fsio::ensureDirectory(work);iiFileProvider::fsio::ensureDirectory(other);viewer=store.create("fixture","private owner header",work).id;}
    std::string session(std::string text,std::string workspace={}) {
        auto s=store.create("fixture","private-system-needle",workspace.empty()?work:workspace);
        auto lease=store.acquire(s.id);a::Message m{{},a::MessageRole::User,text};m.metadata={{"secret","private-metadata-needle"}};lease->append(m);return s.id;
    }
    std::string path(const std::string& id){return iiFileProvider::fsio::PathInfo(directory).join(id+"/transcript.jsonl");}
};
ii::json::Array matches(const ii::json::Object& page){return page["matches"].array();}
}
class SessionHistoryTests final {
public:
    void previewPublicationKeepsCursorButContentEditsInvalidateIt() {
        Fixture f;
        const auto id=f.session("needle first");
        {auto lease=f.store.acquire(id);lease->append({{},a::MessageRole::User,"needle second"});}
        CTEST_CHECK(iiFileProvider::native::Presentation::waitForIdle(std::chrono::seconds(15)));
        const auto native=iiFileProvider::fsio::path(f.path(id));
        (void)iiFileProvider::native::Presentation::prepare(native);
        const iiFileProvider::native::FilePreview preview{"image/png","image",ii::core::decode_base64(
            "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAAC0lEQVR4nGNgAAIAAAUAAXpeqz8AAAAASUVORK5CYII=").value(),1,1};
        a::SessionHistory history(f.directory);
        const auto first=history.search(f.viewer,f.work,{{"query","needle"},{"limit",1}});
        const auto cursor=first["next_cursor"].text();CTEST_CHECK(!cursor.empty());
        for(int publication=0;publication<3;++publication)
            (void)iiFileProvider::native::Presentation::attach(native,preview,{{"publication",std::to_string(publication)}});
        const auto next=history.search(f.viewer,f.work,{{"cursor",cursor}});
        CTEST_COMPARE(matches(next).size(),1);
        const auto changed=history.search(f.viewer,f.work,{{"query","needle"},{"limit",1}})["next_cursor"].text();
        CTEST_CHECK(!changed.empty());
        iiFileProvider::native::Presentation::cancelPending(native);
        const auto modified=std::filesystem::last_write_time(native);
        const auto size=std::filesystem::file_size(native);
        iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(f.path(id));CTEST_CHECK(agent_files::openTranscript(file,filePathForIO));
        auto bytes=agent_files::read(file,file.size());CTEST_CHECK(bytes.contains("needle first"));for(auto pos=bytes.find("needle first");pos!=std::string::npos;pos=bytes.find("needle first",pos+12))
            bytes.replace(pos,std::string_view("needle first").size(),"needle other");
        CTEST_CHECK(file.seek(0));CTEST_COMPARE(agent_files::write(file,bytes),bytes.size());file.flush();CTEST_CHECK(!file.failed());
        file.close();std::filesystem::last_write_time(native,modified);
        CTEST_CHECK(std::filesystem::file_size(native)==size);
        CTEST_CHECK(std::filesystem::last_write_time(native)==modified);
        CTEST_THROWS(Error,history.search(f.viewer,f.work,{{"cursor",changed}}));
    }
    void literalUnicodeSearchAndOwnedWorkspace() {
        try {
        Fixture f;const auto own=f.session("Use 한글 and SDK 6.8 [ready].");f.session("foreign 한글",f.other);
        a::SessionHistory history(f.directory);
        auto page=history.search(f.viewer,f.work,{{"query","한글"}});CTEST_COMPARE(matches(page).size(),1);
        const auto hit=matches(page).front().object();CTEST_COMPARE(hit["session_id"].text(),own);
        CTEST_COMPARE(hit["line"].int32(),2);CTEST_COMPARE(hit["role"].text(),"user");CTEST_COMPARE(hit["field"].text(),"text");
        CTEST_CHECK(hit["byte_offset"].integer()>0);CTEST_CHECK(hit["snippet"].text().contains("한글"));
        CTEST_COMPARE(matches(history.search(f.viewer,f.work,{{"query","sDk 6.8 ["}})).size(),1);
        CTEST_COMPARE(matches(history.search(f.viewer,f.work,{{"query","SDK.*"}})).size(),0);
        CTEST_COMPARE(matches(history.search(f.viewer,f.work,{{"query","private-system-needle"}})).size(),0);
        CTEST_COMPARE(matches(history.search(f.viewer,f.work,{{"query","private-metadata-needle"}})).size(),0);
        CTEST_THROWS(Error,history.search(f.viewer,f.other,{{"query","한글"}}));
        } catch (const std::exception& error) { agent_ctest::fail(__FILE__, __LINE__, error.what()); }
    }
    void repeatedFreshSearchesShareThePreviewReadBoundary() {
        try {
            Fixture f;const auto id=f.session("initial");a::SessionHistory history(f.directory);
            for(int index=0;index<16;++index) {
                {auto lease=f.store.acquire(id);lease->append({{},a::MessageRole::User,std::format("needle {}",index)});}
                const auto page=history.search(f.viewer,f.work,{{"query","needle"},{"session_ids",ii::json::Array{id}},{"limit",50}});
                CTEST_COMPARE(matches(page).size(),index+1);
            }
        } catch(const std::exception& error) {agent_ctest::fail(__FILE__, __LINE__, error.what());}
    }
    void paginatesLargeHistoryWithoutWriterLeaseOrDuplicateResults() {
        Fixture f;const auto id=f.session("begin needle");auto lease=f.store.acquire(id);
        for(int i=0;i<32;++i)lease->append({{},a::MessageRole::User,std::string(50000,'x')+std::format(" needle {}",i)});
        a::SessionHistoryOptions options;options.maxScanBytes=131072;options.maxRecordBytes=65536;
        a::SessionHistory history(f.directory,options);ii::json::Object args{{"query","needle"},{"limit",2}};std::set<std::string> ids;int pages=0;
        do {
            auto page=history.search(f.viewer,f.work,args);CTEST_CHECK(page["scanned_bytes"].integer()<=options.maxScanBytes);
            for(const auto& value:matches(page)){const auto hit=value.object();CTEST_CHECK(!ids.contains(hit["message_id"].text()));ids.insert(hit["message_id"].text());}
            args={{"cursor",page["next_cursor"]},{"limit",2}};CTEST_CHECK(++pages<100);
            // A model appends its own search result between calls. This must
            // not invalidate a search of older, unchanged conversations.
            {auto viewer=f.store.acquire(f.viewer);viewer->append({{},a::MessageRole::User,"Current query progressed"});}
        }while(!args["cursor"].text().empty());
        CTEST_COMPARE(ids.size(),33);CTEST_CHECK(pages>16);CTEST_COMPARE(lease->session().messages.size(),33);
    }
    void cursorCannotCrossOwnerQueryOrSnapshot() {
        Fixture f;const auto id=f.session("needle");{auto lease=f.store.acquire(id);lease->append({{},a::MessageRole::User,"needle second"});}
        const auto other=f.session("another session");a::SessionHistory history(f.directory);
        const auto page=history.search(f.viewer,f.work,{{"query","needle"},{"limit",1}});const auto cursor=page["next_cursor"].text();CTEST_CHECK(!cursor.empty());
        CTEST_THROWS(Error,history.search(other,f.work,{{"cursor",cursor}}));
        CTEST_THROWS(Error,history.search(f.viewer,f.work,{{"cursor",cursor},{"query","changed"}}));
        a::SessionHistory foreign(f.directory);CTEST_THROWS(Error,foreign.search(f.viewer,f.work,{{"cursor",cursor}}));
        {auto lease=f.store.acquire(id);lease->append({{},a::MessageRole::User,"needle appended"});}
        CTEST_THROWS(Error,history.search(f.viewer,f.work,{{"cursor",cursor}}));
    }
    void selectedSessionBoundsAndSymlinks() {
        Fixture f;const auto id=f.session("needle"),other=f.session("foreign needle",f.other);a::SessionHistory history(f.directory);
        CTEST_THROWS(Error,history.search(f.viewer,f.work,{{"query","needle"},{"session_ids",ii::json::Array{other}}}));
        CTEST_THROWS(Error,history.search(f.viewer,f.work,{{"query","needle"},{"session_ids",ii::json::Array{"../other"}}}));
        CTEST_THROWS(Error,history.search(f.viewer,f.work,{{"query","needle"},{"path",f.path(other)}}));
        const auto linked=iiLocalLLM::detail::requestId();CTEST_CHECK(createNativeTestLink(iiFileProvider::fsio::PathInfo(f.directory).join(other),iiFileProvider::fsio::PathInfo(f.directory).join(linked)));
        CTEST_COMPARE(matches(history.search(f.viewer,f.work,{{"query","needle"}})).size(),1);
        CTEST_THROWS(Error,history.search(f.viewer,f.work,{{"query","needle"},{"session_ids",ii::json::Array{linked}}}));
        const auto ownOther=f.session("linked needle");CTEST_CHECK(agent_ctest::remove(f.path(ownOther)));CTEST_CHECK(createNativeTestLink(f.path(other),f.path(ownOther)));
        CTEST_COMPARE(matches(history.search(f.viewer,f.work,{{"query","needle"}})).size(),1);
    }
    void partialTailRemainsUntouchedAndMalformedRecordsFail() {
        try {
        Fixture f;const auto id=f.session("needle");iiFileProvider::native::Device file(false); const auto filePathForIO=iiFileProvider::fsio::path(f.path(id));CTEST_CHECK(agent_ctest::openAppend(file,filePathForIO));agent_files::write(file,"{\"type\":");file.close();
        const auto before=iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::text(filePathForIO)).bytes();a::SessionHistory history(f.directory);
        auto page=history.search(f.viewer,f.work,{{"query","needle"}});CTEST_COMPARE(matches(page).size(),1);
        CTEST_COMPARE(page["incomplete_tails"].int32(),1);CTEST_COMPARE(iiFileProvider::fsio::PathInfo(iiFileProvider::fsio::text(filePathForIO)).bytes(),before);
        CTEST_CHECK(agent_ctest::openAppend(file,filePathForIO));agent_files::write(file,"INVALID}\n");file.close();
        CTEST_THROWS(Error,history.search(f.viewer,f.work,{{"query","needle"}}));
        } catch (const std::exception& error) { agent_ctest::fail(__FILE__, __LINE__, error.what()); }
    }
    void cancellationLimitsAndNativeToolValidation() {
        Fixture f;const auto id=f.session("needle");a::SessionHistory history(f.directory);CancellationToken token;token.cancel();
        CTEST_THROWS(Error,history.search(f.viewer,f.work,{{"query","needle"}},token));
        CTEST_THROWS(Error,history.search(f.viewer,f.work,{{"query"," "}}));
        CTEST_THROWS(Error,history.search(f.viewer,f.work,{{"query","needle"},{"limit",1.5}}));
        CTEST_THROWS(Error,history.search(f.viewer,f.work,{{"query","needle"},{"session_ids",ii::json::Array{id,id}}}));
        a::ToolRegistry registry;registry.add(history.tool());registry.validateInput("SessionSearch",{{"query","needle"}});
        CTEST_THROWS(Error,registry.validateInput("SessionSearch",{{"query","needle"},{"workspace",f.other}}));
        const auto tool=registry.get("SessionSearch");CTEST_CHECK(tool.definition.readOnly);CTEST_CHECK(!tool.isMcp);
        CTEST_COMPARE(matches(tool.execute({{"query","needle"}},{f.viewer,"run",f.work}).data).size(),1);
        a::SessionHistoryOptions tiny;tiny.maxSessions=2;a::SessionHistory limited(f.directory,tiny);f.session("another");
        CTEST_THROWS(Error,limited.search(f.viewer,f.work,{{"query","needle"}}));
        CTEST_COMPARE(matches(limited.search(f.viewer,f.work,{{"query","needle"},{"session_ids",ii::json::Array{id}}})).size(),1);
    }
    void structuredFieldsAndUnicodeExcerpts() {
        try {
        Fixture f;const auto id=f.session("Begin");
        {auto lease=f.store.acquire(id);
            lease->append({{},a::MessageRole::Assistant,{},{{"call","Lookup",{{"query","ARGUMENT_NEEDLE"}}}}});
            a::Message result{{},a::MessageRole::Tool,"Result"};
            result.toolCallId="call";result.data={{"value","DATA_NEEDLE"}};lease->append(result);
            lease->append({{},a::MessageRole::User,agent_ctest::repeat(std::string("😀"),300)+"UNICODE_NEEDLE"+agent_ctest::repeat(std::string("😀"),300)});
        }
        a::SessionHistoryOptions options;options.maxSnippetCharacters=512;a::SessionHistory history(f.directory,options);
        auto hit=matches(history.search(f.viewer,f.work,{{"query","ARGUMENT_NEEDLE"}})).front().object();CTEST_COMPARE(hit["field"].text(),"tool_calls");
        hit=matches(history.search(f.viewer,f.work,{{"query","DATA_NEEDLE"}})).front().object();CTEST_COMPARE(hit["field"].text(),"data");
        hit=matches(history.search(f.viewer,f.work,{{"query","UNICODE_NEEDLE"}})).front().object();const auto snippet=hit["snippet"].text();
        CTEST_CHECK(snippet.size()<=512);CTEST_CHECK(snippet.contains("UNICODE_NEEDLE"));CTEST_COMPARE(std::string(snippet),snippet);CTEST_CHECK(hit["truncated"].flag());
        } catch (const std::exception& error) { agent_ctest::fail(__FILE__, __LINE__, error.what()); }
    }
    void cursorsAreSingleUseBoundedAndExpiring() {
        Fixture f;const auto id=f.session("needle first");{auto lease=f.store.acquire(id);lease->append({{},a::MessageRole::User,"needle second"});}
        CTEST_CHECK(iiFileProvider::native::Presentation::waitForIdle(std::chrono::seconds(15)));
        a::SessionHistoryOptions options;options.maxCursors=1;options.cursorLifetimeMs=60000;
        a::SessionHistory history(f.directory,options);const ii::json::Object args{{"query","needle"},{"limit",1}};
        auto first=history.search(f.viewer,f.work,args);auto cursor=first["next_cursor"].text();CTEST_CHECK(!cursor.empty());
        CTEST_THROWS(Error,history.search(f.viewer,f.work,args));
        const auto next=history.search(f.viewer,f.work,{{"cursor",cursor}});CTEST_CHECK(next["complete"].flag());CTEST_COMPARE(matches(next).size(),1);
        CTEST_THROWS(Error,history.search(f.viewer,f.work,{{"cursor",cursor}}));
        // Capacity/single-use checks must not depend on disk I/O finishing in a
        // very short TTL. Exercise expiration on its own search instance.
        options.cursorLifetimeMs=1000;a::SessionHistory expiring(f.directory,options);
        cursor=expiring.search(f.viewer,f.work,args)["next_cursor"].text();CTEST_CHECK(!cursor.empty());agent_ctest::processFor(1100);
        CTEST_THROWS(Error,expiring.search(f.viewer,f.work,{{"cursor",cursor}}));
        CTEST_CHECK(!expiring.search(f.viewer,f.work,args)["next_cursor"].text().empty());
    }
};
int main(int argc, char** argv)
{
    
    agent_ctest::CTestRunner runner;
    SessionHistoryTests tests;
    runner.run("previewPublicationKeepsCursorButContentEditsInvalidateIt", [&] { tests.previewPublicationKeepsCursorButContentEditsInvalidateIt(); });
    runner.run("literalUnicodeSearchAndOwnedWorkspace", [&] { tests.literalUnicodeSearchAndOwnedWorkspace(); });
    runner.run("repeatedFreshSearchesShareThePreviewReadBoundary", [&] { tests.repeatedFreshSearchesShareThePreviewReadBoundary(); });
    runner.run("paginatesLargeHistoryWithoutWriterLeaseOrDuplicateResults", [&] { tests.paginatesLargeHistoryWithoutWriterLeaseOrDuplicateResults(); });
    runner.run("cursorCannotCrossOwnerQueryOrSnapshot", [&] { tests.cursorCannotCrossOwnerQueryOrSnapshot(); });
    runner.run("selectedSessionBoundsAndSymlinks", [&] { tests.selectedSessionBoundsAndSymlinks(); });
    runner.run("partialTailRemainsUntouchedAndMalformedRecordsFail", [&] { tests.partialTailRemainsUntouchedAndMalformedRecordsFail(); });
    runner.run("cancellationLimitsAndNativeToolValidation", [&] { tests.cancellationLimitsAndNativeToolValidation(); });
    runner.run("structuredFieldsAndUnicodeExcerpts", [&] { tests.structuredFieldsAndUnicodeExcerpts(); });
    runner.run("cursorsAreSingleUseBoundedAndExpiring", [&] { tests.cursorsAreSingleUseBoundedAndExpiring(); });
    return runner.result();
}
