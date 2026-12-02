// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/extension/shared/get_next_result.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/extension/public/api.h"
#include "mongo/db/extension/sdk/get_next_result.h"
#include "mongo/db/extension/sdk/tests/sdk_test.h"
#include "mongo/db/extension/shared/byte_buf_utils.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"

#include <memory>
#include <string>


namespace mongo::extension::sdk {

namespace {

/**
 * A ::MongoExtensionByteBuf that counts its own destruction, so tests can assert the leak contract
 * directly ("the guard freed this buf") instead of relying on a sanitizer to notice a leak.
 */
class CountingByteBuf : public ::MongoExtensionByteBuf {
public:
    CountingByteBuf(const BSONObj& obj, int& destroyCount)
        : ::MongoExtensionByteBuf{&kVTable}, _obj(obj.getOwned()), _destroyCount(destroyCount) {}

    /**
     * Returns a kByteBuf container owning a freshly allocated CountingByteBuf, mimicking a buf an
     * extension transferred to the host.
     */
    static ::MongoExtensionByteContainer makeContainer(const BSONObj& obj, int& destroyCount) {
        ::MongoExtensionByteContainer container{.type =
                                                    ::MongoExtensionByteContainerType::kByteBuf};
        container.bytes.buf = new CountingByteBuf(obj, destroyCount);
        return container;
    }

private:
    static void _extDestroy(::MongoExtensionByteBuf* buf) noexcept {
        auto* countingBuf = static_cast<CountingByteBuf*>(buf);
        ++countingBuf->_destroyCount;
        delete countingBuf;
    }

    static ::MongoExtensionByteView _extGetView(const ::MongoExtensionByteBuf* buf) noexcept {
        return objAsByteView(static_cast<const CountingByteBuf*>(buf)->_obj);
    }

    static const ::MongoExtensionByteBufVTable kVTable;

    BSONObj _obj;
    int& _destroyCount;
};

const ::MongoExtensionByteBufVTable CountingByteBuf::kVTable = {
    .destroy = &CountingByteBuf::_extDestroy,
    .get_view = &CountingByteBuf::_extGetView,
};

/**
 * A byte buf whose vtable is missing get_view, so wrapping it in an ExtensionByteBufHandle
 * tasserts. Its destroy slot is valid, so a guard that still owns the buf can reclaim it.
 */
class NoGetViewByteBuf : public ::MongoExtensionByteBuf {
public:
    explicit NoGetViewByteBuf(int& destroyCount)
        : ::MongoExtensionByteBuf{&kVTable}, _destroyCount(destroyCount) {}

    static ::MongoExtensionByteContainer makeContainer(int& destroyCount) {
        ::MongoExtensionByteContainer container{.type =
                                                    ::MongoExtensionByteContainerType::kByteBuf};
        container.bytes.buf = new NoGetViewByteBuf(destroyCount);
        return container;
    }

private:
    static void _extDestroy(::MongoExtensionByteBuf* buf) noexcept {
        auto* badBuf = static_cast<NoGetViewByteBuf*>(buf);
        ++badBuf->_destroyCount;
        delete badBuf;
    }

    static const ::MongoExtensionByteBufVTable kVTable;

    int& _destroyCount;
};

const ::MongoExtensionByteBufVTable NoGetViewByteBuf::kVTable = {
    .destroy = &NoGetViewByteBuf::_extDestroy,
    .get_view = nullptr,
};

/**
 * A kByteView container over 'obj'. Nothing is transferred, so 'obj' must outlive every guard or
 * result built from the returned container.
 */
::MongoExtensionByteContainer makeViewContainer(const BSONObj& obj) {
    ::MongoExtensionByteContainer container{.type = ::MongoExtensionByteContainerType::kByteView};
    container.bytes.view = objAsByteView(obj);
    return container;
}

/**
 * A kByteView container holding a non-null dangling pointer with len 0, which is what
 * Rust's Vec::as_ptr() yields for an empty Vec. It carries no bytes, so it must read as empty
 * despite the non-null pointer.
 */
::MongoExtensionByteContainer makeDanglingEmptyViewContainer() {
    ::MongoExtensionByteContainer container{.type = ::MongoExtensionByteContainerType::kByteView};
    container.bytes.view = ::MongoExtensionByteView{reinterpret_cast<const uint8_t*>(0x1), 0};
    return container;
}

/**
 * A kByteView container holding null data with a non-zero length. This is never valid BSON, so it
 * must read as empty rather than be dereferenced to read a BSON header.
 */
::MongoExtensionByteContainer makeNullDataViewContainer(uint64_t len) {
    ::MongoExtensionByteContainer container{.type = ::MongoExtensionByteContainerType::kByteView};
    container.bytes.view = ::MongoExtensionByteView{nullptr, len};
    return container;
}

/**
 * A ::MongoExtensionGetNextResult as an extension would hand it back, defaulting both containers to
 * empty. Ownership of anything the containers carry passes to the returned result.
 */
::MongoExtensionGetNextResult makeApiResult(
    ::MongoExtensionGetNextResultCode code,
    ::MongoExtensionByteContainer document = createEmptyByteContainer(),
    ::MongoExtensionByteContainer metadata = createEmptyByteContainer()) {
    return {.code = code, .resultDocument = document, .resultMetadata = metadata};
}

/**
 * An advanced result whose document and metadata are byte views over the given BSONObjs, which must
 * outlive the result.
 */
::MongoExtensionGetNextResult makeAdvancedViewResult(const BSONObj& doc, const BSONObj& metadata) {
    return makeApiResult(::MongoExtensionGetNextResultCode::kAdvanced,
                         makeViewContainer(doc),
                         makeViewContainer(metadata));
}

// Inheriting from sdk::SdkTest ensures we havea valid negotiatedCapabilityVersion(), so these tests
// are self-sufficient.
using ExtensionBSONObjTest = sdk::SdkTest;

TEST_F(ExtensionBSONObjTest, makeAsByteBufSucceeds) {
    auto originalBSONObj = BSON("meow" << "santiago");
    auto extensionBSONObj = makeExtensionBSONObjAsByteBuf(originalBSONObj);
    // clear out the original BSONObj, ensure our ExtensionBSONObj's contents remain valid.
    originalBSONObj = BSONObj();
    auto expectedResultBSON = BSON("meow" << "santiago");
    ASSERT_BSONOBJ_EQ(expectedResultBSON, extensionBSONObj.getUnownedBSONObj());
}

TEST_F(ExtensionBSONObjTest, makeAsByteViewSucceeds) {
    auto expectedResultBSON = BSON("meow" << "santiago");
    auto extensionBSONObj = ExtensionBSONObj::makeAsByteView(expectedResultBSON);
    ASSERT_BSONOBJ_EQ(expectedResultBSON, extensionBSONObj.getUnownedBSONObj());
}

TEST_F(ExtensionBSONObjTest, makeFromByteContainerByteBufRoundtrip) {
    auto originalBSONObj = BSON("meow" << "santiago");
    auto extensionBSONObj = makeExtensionBSONObjAsByteBuf(originalBSONObj);
    // Clear out the original BSONObj, ensure our ExtensionBSONObj's contents remain valid.
    originalBSONObj = BSONObj();
    ::MongoExtensionByteContainer byteContainer = createEmptyByteContainer();
    // Transfer contents to byte container.
    extensionBSONObj.toByteContainer(byteContainer);
    // Use a guarded byte container to prevent memory leaks.
    GuardedByteContainer guardedByteContainer(byteContainer, CapabilityVersion::latestCapability());

    // Ensure contents are empty!
    extensionBSONObj = ExtensionBSONObj{};
    ASSERT_BSONOBJ_EQ(BSONObj(), extensionBSONObj.getUnownedBSONObj());

    ASSERT_TRUE(guardedByteContainer.isByteBuf());

    auto byteBufHandle = guardedByteContainer.releaseByteBuf();
    ::MongoExtensionByteContainer newContainer{.type = ::MongoExtensionByteContainerType::kByteBuf};
    newContainer.bytes.buf = byteBufHandle.release();
    extensionBSONObj = ExtensionBSONObj::makeFromByteContainer(
        GuardedByteContainer(newContainer, CapabilityVersion::latestCapability()));
    ASSERT_BSONOBJ_EQ(BSON("meow" << "santiago"), extensionBSONObj.getUnownedBSONObj());
}

TEST_F(ExtensionBSONObjTest, makeFromByteContainerByteViewRoundtrip) {
    auto originalBSONObj = BSON("meow" << "santiago");
    auto extensionBSONObj = ExtensionBSONObj::makeAsByteView(originalBSONObj);

    ::MongoExtensionByteContainer byteContainer = createEmptyByteContainer();
    // Transfer contents to byte container.
    extensionBSONObj.toByteContainer(byteContainer);
    ASSERT_EQ(::MongoExtensionByteContainerType::kByteView, byteContainer.type);
    // Use a guarded byte container to prevent memory leaks.
    GuardedByteContainer guardedByteContainer(byteContainer, CapabilityVersion::latestCapability());

    // Ensure contents are empty!
    extensionBSONObj = ExtensionBSONObj{};
    ASSERT_BSONOBJ_EQ(BSONObj(), extensionBSONObj.getUnownedBSONObj());

    ASSERT_TRUE(guardedByteContainer.isView());

    ::MongoExtensionByteContainer newContainer{.type =
                                                   ::MongoExtensionByteContainerType::kByteView};
    newContainer.bytes.view = guardedByteContainer.getByteView();
    extensionBSONObj = ExtensionBSONObj::makeFromByteContainer(
        GuardedByteContainer(newContainer, CapabilityVersion::latestCapability()));
    ASSERT_BSONOBJ_EQ(BSON("meow" << "santiago"), extensionBSONObj.getUnownedBSONObj());
}

TEST(GuardedByteContainerTest, destroysUnreleasedByteBuf) {
    int destroyCount = 0;
    auto container = CountingByteBuf::makeContainer(BSON("meow" << "santiago"), destroyCount);
    {
        GuardedByteContainer guard(container, CapabilityVersion::latestCapability());
        ASSERT_TRUE(guard.isByteBuf());
        ASSERT_EQ(0, destroyCount);
    }
    ASSERT_EQ(1, destroyCount);
}

TEST(GuardedByteContainerTest, releasedByteBufOutlivesGuardAndIsDestroyedOnce) {
    int destroyCount = 0;
    auto container = CountingByteBuf::makeContainer(BSON("meow" << "santiago"), destroyCount);
    {
        ExtensionByteBufHandle handle = [&] {
            GuardedByteContainer guard(container, CapabilityVersion::latestCapability());
            return guard.releaseByteBuf();
        }();
        // The guard is gone, but ownership moved to the handle, so nothing has been freed yet.
        ASSERT_EQ(0, destroyCount);
        ASSERT_TRUE(handle.isValid());
        ASSERT_BSONOBJ_EQ(BSON("meow" << "santiago"), bsonObjFromByteView(handle->getByteView()));
    }
    ASSERT_EQ(1, destroyCount);
}

TEST(GuardedByteContainerTest, releaseByteBufThrowingStillReclaimsBufExactlyOnce) {
    int destroyCount = 0;
    auto container = NoGetViewByteBuf::makeContainer(destroyCount);
    {
        GuardedByteContainer guard(container, CapabilityVersion::latestCapability());
        // Wrapping the buf fails: the extension's vtable has no get_view, so the Handle's
        // VTableAPI member tasserts. The buf is still reclaimed, but by a subtle route -- Handle
        // initializes its owning unique_ptr member before the VTableAPI that throws, so unwinding
        // the partially constructed Handle runs the deleter. releaseByteBuf() has already nulled
        // the guard's own buf pointer by then, so the guard's destructor correctly does nothing
        // and there is no double free.
        ASSERT_TASSERT_CODE(guard.releaseByteBuf(), ErrorCodes::InvalidExtensionVTable);
        ASSERT_EQ(1, destroyCount);
    }
    ASSERT_EQ(1, destroyCount);
}

TEST(GuardedByteContainerTest, releaseByteBufOnViewContainerTasserts) {
    auto doc = BSON("meow" << "santiago");
    auto container = makeViewContainer(doc);

    GuardedByteContainer guard(container, CapabilityVersion::latestCapability());
    ASSERT_TASSERT_CODE(guard.releaseByteBuf(), 11357809);
}

TEST(GuardedByteContainerTest, releaseByteBufOnNullBufByteBufTasserts) {
    // A kByteBuf whose buf is null is malformed: the container claims to carry a byte buf but
    // transferred none. The constructor only clears the source when the buf is non-null, so it
    // copies this container verbatim and the guard ends up holding {kByteBuf, nullptr}. Releasing a
    // guard that holds no ByteBuf must fail loudly, as it does for a view container above, rather
    // than silently returning an invalid handle.
    ::MongoExtensionByteContainer container{.type = ::MongoExtensionByteContainerType::kByteBuf};
    container.bytes.buf = nullptr;

    GuardedByteContainer guard(container, CapabilityVersion::latestCapability());
    ASSERT_TRUE(guard.isByteBuf());
    ASSERT_TRUE(guard.isEmpty());

    ASSERT_TASSERT_CODE(guard.releaseByteBuf(), 11357809);
}

TEST(GuardedByteContainerTest, adoptingByteBufClearsSourceContainer) {
    int destroyCount = 0;
    auto container = CountingByteBuf::makeContainer(BSON("meow" << "santiago"), destroyCount);
    {
        GuardedByteContainer guard(container, CapabilityVersion::latestCapability());
        // Ownership moved into the guard, so the source must not be left holding the buf pointer
        // for a second reclaim path to find.
        ASSERT_EQ(::MongoExtensionByteContainerType::kByteView, container.type);
        ASSERT_EQ(nullptr, container.bytes.view.data);
        ASSERT_EQ(0, container.bytes.view.len);
        // The guard kept its own copy, so it still knows it holds a buf.
        ASSERT_TRUE(guard.isByteBuf());
    }
    ASSERT_EQ(1, destroyCount);
}

TEST(GuardedByteContainerTest, viewSourceContainerIsLeftUntouched) {
    // Nothing is transferred for a view, so the guard must not claim it by clearing the source.
    auto doc = BSON("meow" << "santiago");
    auto container = makeViewContainer(doc);

    GuardedByteContainer guard(container, CapabilityVersion::latestCapability());
    ASSERT_EQ(::MongoExtensionByteContainerType::kByteView, container.type);
    ASSERT_EQ(objAsByteView(doc).data, container.bytes.view.data);
    ASSERT_EQ(objAsByteView(doc).len, container.bytes.view.len);
}

TEST(GuardedByteContainerTest, mutatingSourceAfterConstructionDoesNotAffectGuard) {
    int destroyCount = 0;
    auto container = CountingByteBuf::makeContainer(BSON("meow" << "santiago"), destroyCount);
    {
        GuardedByteContainer guard(container, CapabilityVersion::latestCapability());

        // Whatever the caller subsequently does to its container, the guard holds its own copy and
        // still owns (and frees) exactly the buf it adopted.
        container.type = ::MongoExtensionByteContainerType::kByteView;
        container.bytes.view = ::MongoExtensionByteView{reinterpret_cast<const uint8_t*>(0x1), 99};

        ASSERT_TRUE(guard.isByteBuf());
        ASSERT_FALSE(guard.isView());
        ASSERT_EQ(::MongoExtensionByteContainerType::kByteBuf, guard.type());
        ASSERT_EQ(0, destroyCount);
    }
    ASSERT_EQ(1, destroyCount);
}

TEST(GuardedByteContainerTest, viewContainerIsNotDestroyed) {
    // A kByteView container points at memory owned by the extension, which the guard must not
    // free. If it did, reading 'doc' below would be a use-after-free.
    auto doc = BSON("meow" << "santiago");
    auto container = makeViewContainer(doc);
    {
        GuardedByteContainer guard(container, CapabilityVersion::latestCapability());
        ASSERT_TRUE(guard.isView());
        ASSERT_FALSE(guard.isByteBuf());
    }
    ASSERT_BSONOBJ_EQ(BSON("meow" << "santiago"), doc);
}

TEST(GuardedByteContainerTest, moveTransfersOwnershipAndDestroysExactlyOnce) {
    int destroyCount = 0;
    auto container = CountingByteBuf::makeContainer(BSON("meow" << "santiago"), destroyCount);
    {
        GuardedByteContainer source(container, CapabilityVersion::latestCapability());
        {
            GuardedByteContainer destination(std::move(source));
            ASSERT_TRUE(destination.isByteBuf());
            // The moved-from guard no longer claims ownership of anything.
            ASSERT_FALSE(source.isByteBuf());  // NOLINT(bugprone-use-after-move)
            ASSERT_TRUE(source.isEmpty());     // NOLINT(bugprone-use-after-move)
            ASSERT_EQ(0, destroyCount);
        }
        // The destination owned the buf and freed it.
        ASSERT_EQ(1, destroyCount);
    }
    // The moved-from source must not double free on its way out.
    ASSERT_EQ(1, destroyCount);
}

TEST(GuardedByteContainerTest, moveCarriesCapabilityAndGuardedContainerReference) {
    int destroyCount = 0;
    auto container = CountingByteBuf::makeContainer(BSON("meow" << "santiago"), destroyCount);
    {
        GuardedByteContainer source(container, CapabilityVersion::latestCapability());
        GuardedByteContainer destination(std::move(source));
        // Both the capability and the reference to the guarded container survive the move.
        ASSERT_EQ(CapabilityVersion::latestCapability().toString(),
                  destination.getCapabilityVersion().toString());
        ASSERT_EQ(::MongoExtensionByteContainerType::kByteBuf, destination.type());
    }
    ASSERT_EQ(1, destroyCount);
}

TEST(GuardedByteContainerTest, movedFromContainerIsEmptyAndRejectsReleaseByteBuf) {
    int destroyCount = 0;
    auto container = CountingByteBuf::makeContainer(BSON("meow" << "santiago"), destroyCount);
    {
        GuardedByteContainer source(container, CapabilityVersion::latestCapability());
        GuardedByteContainer destination(std::move(source));

        // NOLINTBEGIN(bugprone-use-after-move)
        // A moved-from guard reads as an empty view rather than as a container still claiming the
        // buf, so the destructor has nothing to free and accessors stay safe to call.
        ASSERT_FALSE(source.isByteBuf());
        ASSERT_TRUE(source.isView());
        ASSERT_TRUE(source.isEmpty());
        ASSERT_EQ(::MongoExtensionByteContainerType::kByteView, source.type());
        ASSERT_EQ(nullptr, source.getByteView().data);
        ASSERT_EQ(0, source.getByteView().len);

        ASSERT_TASSERT_CODE(source.releaseByteBuf(), 11357809);
        // NOLINTEND(bugprone-use-after-move)
    }
    ASSERT_EQ(1, destroyCount);
}

TEST(GuardedByteContainerTest, releasedHandleCarriesConstructionCapability) {
    int destroyCount = 0;
    auto container = CountingByteBuf::makeContainer(BSON("meow" << "santiago"), destroyCount);
    // Deliberately not the latest capability: the guard must wrap the transferred buf at the
    // version negotiated with the extension that produced it, not at a hardcoded default.
    const auto capability = CapabilityVersion::legacyCapability();
    ASSERT_NE(CapabilityVersion::latestCapability().toString(), capability.toString());
    {
        GuardedByteContainer guard(container, capability);
        ASSERT_EQ(capability.toString(), guard.getCapabilityVersion().toString());

        auto handle = guard.releaseByteBuf();
        ASSERT_EQ(capability.toString(), handle->getCapabilityVersion().toString());
    }
    ASSERT_EQ(1, destroyCount);
}

TEST(GuardedGetNextResultTest, destroysBothUnreleasedByteBufs) {
    int documentDestroyCount = 0;
    int metadataDestroyCount = 0;
    auto apiResult = makeApiResult(
        ::MongoExtensionGetNextResultCode::kEOF,
        CountingByteBuf::makeContainer(BSON("meow" << "santiago"), documentDestroyCount),
        CountingByteBuf::makeContainer(BSON("purr" << 1), metadataDestroyCount));
    {
        GuardedGetNextResult guard(apiResult, CapabilityVersion::latestCapability());
        ASSERT_EQ(::MongoExtensionGetNextResultCode::kEOF, guard.code());
        ASSERT_EQ(0, documentDestroyCount);
        ASSERT_EQ(0, metadataDestroyCount);
    }
    // Neither container was consumed, so both transferred bufs must have been reclaimed.
    ASSERT_EQ(1, documentDestroyCount);
    ASSERT_EQ(1, metadataDestroyCount);
}

TEST(GuardedGetNextResultTest, releasingDocumentLeavesMetadataGuarded) {
    int documentDestroyCount = 0;
    int metadataDestroyCount = 0;
    auto apiResult = makeApiResult(
        ::MongoExtensionGetNextResultCode::kAdvanced,
        CountingByteBuf::makeContainer(BSON("meow" << "santiago"), documentDestroyCount),
        CountingByteBuf::makeContainer(BSON("purr" << 1), metadataDestroyCount));
    {
        GuardedByteContainer document = [&] {
            GuardedGetNextResult guard(apiResult, CapabilityVersion::latestCapability());
            return guard.releaseDocument();
        }();
        // The GuardedGetNextResult reclaimed the metadata it still owned, but not the document it
        // handed off.
        ASSERT_EQ(0, documentDestroyCount);
        ASSERT_EQ(1, metadataDestroyCount);
        ASSERT_TRUE(document.isByteBuf());
    }
    ASSERT_EQ(1, documentDestroyCount);
}

TEST(GuardedGetNextResultTest, constructionClearsTransferredBufsFromCallerResult) {
    int documentDestroyCount = 0;
    int metadataDestroyCount = 0;
    auto apiResult = makeApiResult(
        ::MongoExtensionGetNextResultCode::kAdvanced,
        CountingByteBuf::makeContainer(BSON("meow" << "santiago"), documentDestroyCount),
        CountingByteBuf::makeContainer(BSON("purr" << 1), metadataDestroyCount));
    {
        GuardedGetNextResult guard(apiResult, CapabilityVersion::latestCapability());
        // The caller's result no longer owns either buf; the guards do.
        ASSERT_TRUE(GuardedByteContainer::isEmptyByteContainer(apiResult.resultDocument));
        ASSERT_TRUE(GuardedByteContainer::isEmptyByteContainer(apiResult.resultMetadata));
        ASSERT_TRUE(guard.hasDocument());
        ASSERT_TRUE(guard.hasMetadata());
    }
    ASSERT_EQ(1, documentDestroyCount);
    ASSERT_EQ(1, metadataDestroyCount);
}

TEST(GuardedGetNextResultTest, exposesCodeAndContainerOccupancy) {
    auto doc = BSON("meow" << "santiago");
    auto metadata = BSON("purr" << 1);
    auto apiResult = makeAdvancedViewResult(doc, metadata);

    GuardedGetNextResult guard(apiResult, CapabilityVersion::latestCapability());
    ASSERT_EQ(::MongoExtensionGetNextResultCode::kAdvanced, guard.code());
    ASSERT_TRUE(guard.hasDocument());
    ASSERT_TRUE(guard.hasMetadata());
}

TEST(GuardedGetNextResultTest, emptyContainersReportNoDocumentOrMetadata) {
    auto apiResult = makeApiResult(::MongoExtensionGetNextResultCode::kEOF);

    GuardedGetNextResult guard(apiResult, CapabilityVersion::latestCapability());
    ASSERT_FALSE(guard.hasDocument());
    ASSERT_FALSE(guard.hasMetadata());
}

TEST(GuardedGetNextResultTest, metadataRemainsReadableAfterDocumentRelease) {
    auto doc = BSON("meow" << "santiago");
    auto metadata = BSON("purr" << 1);
    auto apiResult = makeAdvancedViewResult(doc, metadata);

    GuardedGetNextResult guard(apiResult, CapabilityVersion::latestCapability());
    auto guardedDocument = guard.releaseDocument();
    ASSERT_TRUE(guardedDocument.isView());
    ASSERT_BSONOBJ_EQ(doc, bsonObjFromByteView(guardedDocument.getByteView()));

    auto guardedMetadata = guard.releaseMetadata();
    ASSERT_TRUE(guardedMetadata.isView());
    ASSERT_BSONOBJ_EQ(metadata, bsonObjFromByteView(guardedMetadata.getByteView()));
}

TEST(GuardedGetNextResultTest, doubleReleaseYieldsEmptyContainerAndDoesNotDoubleFree) {
    int destroyCount = 0;
    auto apiResult =
        makeApiResult(::MongoExtensionGetNextResultCode::kAdvanced,
                      CountingByteBuf::makeContainer(BSON("meow" << "santiago"), destroyCount));
    {
        GuardedGetNextResult guard(apiResult, CapabilityVersion::latestCapability());
        auto first = guard.releaseDocument();
        ASSERT_TRUE(first.isByteBuf());

        // The second release hands back an already-emptied container rather than a second claim
        // on the same buf.
        auto second = guard.releaseDocument();
        ASSERT_FALSE(second.isByteBuf());
        ASSERT_TRUE(second.isEmpty());
    }
    ASSERT_EQ(1, destroyCount);
}

TEST(ExtensionGetNextResultTest, isEmptyByteContainerTreatsDanglingEmptyViewAsEmpty) {
    auto container = makeDanglingEmptyViewContainer();
    ASSERT_TRUE(GuardedByteContainer::isEmptyByteContainer(container));
}

TEST(ExtensionGetNextResultTest, isEmptyByteContainerNullEmptyView) {
    auto container = createEmptyByteContainer();
    ASSERT_TRUE(GuardedByteContainer::isEmptyByteContainer(container));
}

TEST(ExtensionGetNextResultTest, isEmptyByteContainerTreatsNullDataWithBogusLengthAsEmpty) {
    auto container = makeNullDataViewContainer(5);
    ASSERT_TRUE(GuardedByteContainer::isEmptyByteContainer(container));
}

TEST(ExtensionGetNextResultTest, makeFromApiResultAdvancedEmptyDocumentThrows) {
    auto apiResult = makeApiResult(::MongoExtensionGetNextResultCode::kAdvanced,
                                   makeDanglingEmptyViewContainer());

    ASSERT_THROWS_CODE(
        ExtensionGetNextResult::makeFromApiResult(apiResult, CapabilityVersion::latestCapability()),
        DBException,
        ErrorCodes::ExtensionSerializationError);
}

TEST(ExtensionGetNextResultTest, makeFromApiResultAdvancedDanglingEmptyMetadataSkipsMetadata) {
    auto doc = BSON("meow" << "santiago");
    auto apiResult = makeApiResult(::MongoExtensionGetNextResultCode::kAdvanced,
                                   makeViewContainer(doc),
                                   makeDanglingEmptyViewContainer());

    auto result =
        ExtensionGetNextResult::makeFromApiResult(apiResult, CapabilityVersion::latestCapability());
    ASSERT_EQ(GetNextCode::kAdvanced, result.code);
    ASSERT_TRUE(result.resultDocument.has_value());
    ASSERT_FALSE(result.resultMetadata.has_value());  // dangling-empty metadata skipped
}

TEST(ExtensionGetNextResultTest, makeFromApiResultAdvancedNullDataWithBogusLengthThrows) {
    // isEmptyByteContainer's `data == nullptr` branch must reject the document before
    // bsonObjFromByteView() dereferences null to read the BSON header.
    auto apiResult =
        makeApiResult(::MongoExtensionGetNextResultCode::kAdvanced, makeNullDataViewContainer(5));

    ASSERT_THROWS_CODE(
        ExtensionGetNextResult::makeFromApiResult(apiResult, CapabilityVersion::latestCapability()),
        DBException,
        ErrorCodes::ExtensionSerializationError);
}

TEST(ExtensionGetNextResultTest, makeFromApiResultPauseReclaimsTransferredDocumentBuf) {
    int destroyCount = 0;
    auto apiResult =
        makeApiResult(::MongoExtensionGetNextResultCode::kPauseExecution,
                      CountingByteBuf::makeContainer(BSON("meow" << "santiago"), destroyCount));

    auto result =
        ExtensionGetNextResult::makeFromApiResult(apiResult, CapabilityVersion::latestCapability());
    ASSERT_EQ(GetNextCode::kPauseExecution, result.code);
    ASSERT_FALSE(result.resultDocument.has_value());
    ASSERT_FALSE(result.resultMetadata.has_value());
    // get_next() transfers ownership of a kByteBuf regardless of the result code, but only the
    // kAdvanced path consumes it, so this buf must have been reclaimed.
    ASSERT_EQ(1, destroyCount);
}

TEST(ExtensionGetNextResultTest, makeFromApiResultEOFReclaimsTransferredMetadataBuf) {
    int destroyCount = 0;
    auto apiResult = makeApiResult(::MongoExtensionGetNextResultCode::kEOF,
                                   createEmptyByteContainer(),
                                   CountingByteBuf::makeContainer(BSON("purr" << 1), destroyCount));

    auto result =
        ExtensionGetNextResult::makeFromApiResult(apiResult, CapabilityVersion::latestCapability());
    ASSERT_EQ(GetNextCode::kEOF, result.code);
    ASSERT_FALSE(result.resultDocument.has_value());
    ASSERT_FALSE(result.resultMetadata.has_value());
    ASSERT_EQ(1, destroyCount);
}

TEST(ExtensionGetNextResultTest, makeFromApiResultAdvancedFailingDocumentBufReclaimsBoth) {
    int documentDestroyCount = 0;
    int metadataDestroyCount = 0;
    auto apiResult =
        makeApiResult(::MongoExtensionGetNextResultCode::kAdvanced,
                      NoGetViewByteBuf::makeContainer(documentDestroyCount),
                      CountingByteBuf::makeContainer(BSON("purr" << 1), metadataDestroyCount));

    // Both containers are non-empty, so makeAdvancedFromApiResult() gets past its emptiness checks
    // and starts moving ownership before the document conversion fails. Whichever of the two
    // conversions the compiler evaluates first, neither buf may leak or be freed twice.
    ASSERT_TASSERT_CODE(
        ExtensionGetNextResult::makeFromApiResult(apiResult, CapabilityVersion::latestCapability()),
        ErrorCodes::InvalidExtensionVTable);
    ASSERT_EQ(1, documentDestroyCount);
    ASSERT_EQ(1, metadataDestroyCount);
}

TEST(ExtensionGetNextResultTest, makeFromApiResultAdvancedFailingMetadataBufReclaimsBoth) {
    int documentDestroyCount = 0;
    int metadataDestroyCount = 0;
    auto apiResult = makeApiResult(
        ::MongoExtensionGetNextResultCode::kAdvanced,
        CountingByteBuf::makeContainer(BSON("meow" << "santiago"), documentDestroyCount),
        NoGetViewByteBuf::makeContainer(metadataDestroyCount));

    // The mirror image: the document converts cleanly and its ExtensionBSONObj must be unwound
    // when the metadata conversion fails.
    ASSERT_TASSERT_CODE(
        ExtensionGetNextResult::makeFromApiResult(apiResult, CapabilityVersion::latestCapability()),
        ErrorCodes::InvalidExtensionVTable);
    ASSERT_EQ(1, documentDestroyCount);
    ASSERT_EQ(1, metadataDestroyCount);
}

TEST(ExtensionGetNextResultTest, makeFromApiResultAdvancedEmptyDocumentReclaimsMetadataBuf) {
    int destroyCount = 0;
    auto apiResult = makeApiResult(::MongoExtensionGetNextResultCode::kAdvanced,
                                   makeDanglingEmptyViewContainer(),
                                   CountingByteBuf::makeContainer(BSON("purr" << 1), destroyCount));

    ASSERT_THROWS_CODE(
        ExtensionGetNextResult::makeFromApiResult(apiResult, CapabilityVersion::latestCapability()),
        DBException,
        ErrorCodes::ExtensionSerializationError);
    // A misbehaving extension must not leak the metadata buf when the document is rejected.
    ASSERT_EQ(1, destroyCount);
}
}  // namespace
}  // namespace mongo::extension::sdk
