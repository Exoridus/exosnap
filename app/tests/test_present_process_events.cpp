#include "PresentMonTraceConsumer.hpp"

#include "ETW/Microsoft_Windows_Kernel_Process.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace {

// Supply the producer's schema directly, without opening ETW or depending on
// process event metadata installed on the test machine.
struct ProcessRecord {
    EVENT_RECORD record{};
    std::vector<uint8_t> payload;

    ProcessRecord(PMTraceConsumer& consumer, bool start) {
        constexpr uint32_t process_id = 42;
        constexpr wchar_t image[] = L"C:\\fixture\\process-fixture.exe";
        payload.resize(sizeof(process_id) + sizeof(image));
        std::memcpy(payload.data(), &process_id, sizeof(process_id));
        std::memcpy(payload.data() + sizeof(process_id), image, sizeof(image));
        record.EventHeader.ProviderId = Microsoft_Windows_Kernel_Process::GUID;
        record.EventHeader.EventDescriptor.Id = start ? Microsoft_Windows_Kernel_Process::ProcessStart_Start::Id
                                                      : Microsoft_Windows_Kernel_Process::ProcessStop_Stop::Id;
        record.EventHeader.TimeStamp.QuadPart = start ? 100 : 200;
        record.UserData = payload.data();
        record.UserDataLength = static_cast<USHORT>(payload.size());

        constexpr wchar_t process_name[] = L"ProcessID";
        constexpr wchar_t image_name[] = L"ImageName";
        constexpr size_t names_offset =
            offsetof(TRACE_EVENT_INFO, EventPropertyInfoArray) + 2 * sizeof(EVENT_PROPERTY_INFO);
        std::vector<uint8_t> schema(names_offset + sizeof(process_name) + sizeof(image_name));
        auto* info = reinterpret_cast<TRACE_EVENT_INFO*>(schema.data());
        info->PropertyCount = info->TopLevelPropertyCount = 2;
        auto& process = info->EventPropertyInfoArray[0];
        process.NameOffset = static_cast<ULONG>(names_offset);
        process.nonStructType.InType = TDH_INTYPE_UINT32;
        process.length = sizeof(process_id);
        process.count = 1;
        auto& filename = info->EventPropertyInfoArray[1];
        filename.NameOffset = static_cast<ULONG>(names_offset + sizeof(process_name));
        filename.nonStructType.InType = TDH_INTYPE_UNICODESTRING;
        filename.count = 1;
        std::memcpy(schema.data() + names_offset, process_name, sizeof(process_name));
        std::memcpy(schema.data() + names_offset + sizeof(process_name), image_name, sizeof(image_name));
        consumer.mMetadata.metadata_.emplace(
            EventMetadataKey{record.EventHeader.ProviderId, record.EventHeader.EventDescriptor}, std::move(schema));
    }
};

TEST(PresentMonProcessEvents, DefaultConsumerRetainsProcessLifecycleRecords) {
    PMTraceConsumer consumer;
    ASSERT_TRUE(consumer.mTrackProcessEvents);
    ProcessRecord start(consumer, true);
    ProcessRecord stop(consumer, false);
    consumer.HandleProcessEvent(&start.record);
    consumer.HandleProcessEvent(&stop.record);
    std::vector<ProcessEvent> events;
    consumer.DequeueProcessEvents(events);
    ASSERT_EQ(events.size(), 2U);
    EXPECT_TRUE(events[0].IsStartEvent);
    EXPECT_EQ(events[0].ProcessId, 42U);
    EXPECT_EQ(events[0].QpcTime, 100U);
    EXPECT_EQ(events[0].ImageFileName, L"process-fixture.exe");
    EXPECT_FALSE(events[1].IsStartEvent);
    EXPECT_EQ(events[1].ProcessId, 42U);
    EXPECT_EQ(events[1].QpcTime, 200U);
}

TEST(PresentMonProcessEvents, OptedOutConsumerDoesNotRetainProcessLifecycleRecords) {
    PMTraceConsumer consumer;
    consumer.mTrackProcessEvents = false;
    ProcessRecord start(consumer, true);
    ProcessRecord stop(consumer, false);
    // No reader drains the queue during this burst, as in the production backend.
    for (size_t i = 0; i < 4096; ++i) {
        consumer.HandleProcessEvent(&start.record);
        consumer.HandleProcessEvent(&stop.record);
    }
    std::vector<ProcessEvent> events;
    consumer.DequeueProcessEvents(events);
    EXPECT_TRUE(events.empty());
}

} // namespace
