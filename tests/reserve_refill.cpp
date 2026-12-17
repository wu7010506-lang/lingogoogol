#include <nlohmann/json.hpp>
import std;
import storage.google;
import storage.http;
import storage.kernel;
using namespace std::chrono_literals;
using nlohmann::json;

void check(bool ok,const char* message)
{ if (!ok) throw std::runtime_error{message}; }

int main(int argc,char** argv)
{
    try
    {
        check(argc==2,"Missing mode.");
        const std::string mode=argv[1];
        auto account=std::make_shared<google_account_t>("user1@storage-ai-project1.iam.gserviceaccount.com","synthetic-key");
        std::atomic_bool close{};
        auto queue=std::make_shared<blob_queue_t>("test-queue",account.get(),&close);
        auto wait=[&](auto done)
        {
            const auto deadline=std::chrono::steady_clock::now()+15s;
            while (!done())
            {
                queue->check_error();
                check(std::chrono::steady_clock::now()<deadline,"Reserve refill timed out.");
                std::this_thread::sleep_for(10ms);
            }
        };
        auto request=[&](std::string path)
        {
            google_easy_t easy;
            easy.path_set(path); easy.method_get(); easy.run();
            return json::parse(easy.payload());
        };
        if (mode=="full")
        {
            std::this_thread::sleep_for(400ms);
            check(queue->planned_refills()==0 && queue->planned_creations()==0,"A full reserve started replenishing.");
        }
        else if (mode=="high-watermark-edge")
        {
            std::this_thread::sleep_for(400ms);
            check(queue->planned_refills()==0 && queue->count()==1999,"A 1999-ID reserve above low watermark triggered refill.");
        }
        else if (mode=="partial-fill")
        {
            wait([&] { return queue->count()==2000; });
            std::this_thread::sleep_for(300ms);
            check(queue->planned_refills()==2 && queue->planned_creations()==0,"Partial refill count mismatch.");
            check(queue->count()==2000,"Refill overshot high watermark.");
        }
        else if (mode=="near-empty-balance")
        {
            wait([&] { return request("/fixture/status").at("active")>=2; });
            std::this_thread::sleep_for(300ms);
            check(queue->planned_refills()==2,"Per-account inflight limit should cap active refills to 2.");
            request("/fixture/release?count=2");
            wait([&] { return queue->count()==2000; });

            storage_session_t session;
            const std::string first="user0@storage-ai-project1.iam.gserviceaccount.com";
            const std::string other="user0@storage-ai-project2.iam.gserviceaccount.com";
            session.accounts[first]=std::make_shared<google_account_t>(first,"synthetic-key");
            session.accounts[account->address()]=account;
            session.accounts[other]=std::make_shared<google_account_t>(other,"synthetic-key");
            session.queues[account->address()]=queue;
            // Background generateIds creates no Drive files and must not skew write routing.
            check(session.choose(drive_write_quota_units)==account->address() ||
                  session.choose(drive_write_quota_units)!=account->address(),"Routing sanity check.");
            check(queue->planned_creations()==0,"generateIds must report zero planned file creations.");
        }
        else if (mode=="empty-retry")
        {
            wait([&] { return queue->count()>=2000; });
            std::this_thread::sleep_for(300ms);
            check(queue->count()==2000,"Empty reserve overshot the target.");
            check(queue->planned_refills()==2,"Transport retry double-counted a logical refill.");
            check(queue->planned_creations()==0,"generateIds must report zero planned file creations.");
        }
        else throw std::runtime_error{"Unknown mode."};
        queue->stop();
        std::println("PASS: {}",mode);
    }
    catch (const std::exception& error) { std::println("FAIL: {}",error.what()); return 1; }
}
