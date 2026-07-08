#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/ObjectStorages/ObjectStorageIteratorAsync.h>
#include <Common/CurrentMetrics.h>
#include <Common/setThreadName.h>

#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace CurrentMetrics
{
    extern const Metric ObjectStorageAzureThreads;
    extern const Metric ObjectStorageAzureThreadsActive;
    extern const Metric ObjectStorageAzureThreadsScheduled;
}

using namespace DB;

namespace
{

/// An async list iterator whose pages are fully scripted, so we can reproduce a
/// backend (e.g. Azure Blob Storage) that returns an empty page together with a
/// continuation token ("there are more pages") in the middle of a listing.
class ScriptedIteratorAsync : public IObjectStorageIteratorAsync
{
public:
    struct Page
    {
        std::vector<std::string> names;   /// object keys returned by this page (may be empty)
        bool has_next;                    /// whether the backend reports more pages after this one
    };

    explicit ScriptedIteratorAsync(std::deque<Page> pages_)
        : IObjectStorageIteratorAsync(
            CurrentMetrics::ObjectStorageAzureThreads,
            CurrentMetrics::ObjectStorageAzureThreadsActive,
            CurrentMetrics::ObjectStorageAzureThreadsScheduled,
            ThreadName::AZURE_LIST_POOL)
        , pages(std::move(pages_))
    {
    }

    ~ScriptedIteratorAsync() override
    {
        if (!deactivated)
            deactivate();
    }

private:
    bool getBatchAndCheckNext(RelativePathsWithMetadata & batch) override
    {
        if (pages.empty())
            return false;

        Page page = pages.front();
        pages.pop_front();

        for (const auto & name : page.names)
            batch.emplace_back(std::make_shared<RelativePathWithMetadata>(name));

        return page.has_next;
    }

    std::deque<Page> pages;
};

std::vector<std::string> listAll(IObjectStorageIterator & it)
{
    std::vector<std::string> result;
    while (it.isValid())
    {
        result.push_back(it.current()->getPath());
        it.next();
    }
    return result;
}

}

/// An empty page that carries a continuation token must not end the listing:
/// the iterator has to keep following the token. Azure Blob Storage returns such
/// empty-page-with-marker responses (e.g. at internal partition boundaries), and
/// treating them as end-of-listing silently skips every object on later pages.
TEST(ObjectStorageIteratorAsync, EmptyPageWithContinuationTokenDoesNotStopListing)
{
    ScriptedIteratorAsync it(std::deque<ScriptedIteratorAsync::Page>{
        {{}, true},              /// empty page, but more pages follow
        {{"a", "b"}, true},      /// real objects, still more pages
        {{}, true},              /// empty intermediate page
        {{"c"}, false},          /// last objects, no more pages
    });

    EXPECT_EQ(listAll(it), (std::vector<std::string>{"a", "b", "c"}));
}

/// Sanity check: an empty listing with no continuation token is correctly finished.
TEST(ObjectStorageIteratorAsync, EmptyListingIsFinished)
{
    ScriptedIteratorAsync it(std::deque<ScriptedIteratorAsync::Page>{{{}, false}});
    EXPECT_TRUE(listAll(it).empty());
}
