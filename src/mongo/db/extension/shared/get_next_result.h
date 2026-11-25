// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/db/extension/shared/handle/byte_buf_handle.h"
#include "mongo/util/modules.h"

namespace mongo::extension {

/**
 * GuardedByteContainer is a guard around a MongoExtensionByteContainer.
 * It is a helper used to ensure a ::MongoExtensionByteContainer does not leak memory if its
 * contents are not released before the object goes out of scope.
 *
 * When the source container carries a byte buf, ownership transfers to the guard and the source is
 * reset to an empty container, so a kByteBuf container is never left holding a pointer it no longer
 * owns. A kByteView container is left untouched; its memory belongs to the extension and nothing is
 * transferred.
 */
class GuardedByteContainer {
public:
    GuardedByteContainer(::MongoExtensionByteContainer& byteContainer, CapabilityVersion capability)
        : _byteContainer(byteContainer.type == MongoExtensionByteContainerType::kByteBuf &&
                                 byteContainer.bytes.buf
                             ? std::exchange(byteContainer, createEmptyByteContainer())
                             : byteContainer),
          _capability(std::move(capability)) {}

    ~GuardedByteContainer() {
        if (isByteBuf()) {
            ExtensionByteBufHandle::ExtensionObjectDeleter::destroyExtensionObj(
                _byteContainer.bytes.buf);
        }
    }

    GuardedByteContainer(const GuardedByteContainer& other) = delete;
    GuardedByteContainer& operator=(const GuardedByteContainer& other) = delete;

    GuardedByteContainer(GuardedByteContainer&& other)
        : _byteContainer(std::exchange(other._byteContainer, createEmptyByteContainer())),
          _capability(other._capability) {}

    GuardedByteContainer& operator=(GuardedByteContainer&& other) = delete;

    bool isView() const {
        return _byteContainer.type == ::MongoExtensionByteContainerType::kByteView;
    }

    bool isByteBuf() const {
        return _byteContainer.type == ::MongoExtensionByteContainerType::kByteBuf;
    }

    /**
     * Transfers owneship of the byte buf to the caller. Callers must make sure the container holds
     * a ByteBuf before calling this method. A container that claims kByteBuf but carries a null buf
     * is malformed and fails here rather than handing back an invalid handle.
     */
    ExtensionByteBufHandle releaseByteBuf() {
        tassert(11357809, "GuardedByteContainer did not have a ByteBuf", isByteBuf() && !isEmpty());
        ExtensionByteBufHandle handle{std::exchange(_byteContainer.bytes.buf, nullptr),
                                      _capability};
        _byteContainer = createEmptyByteContainer();
        return handle;
    }

    /**
     * Callers must make sure the container holds a ByteView via isView() or by checking the type
     * before calling this method.
     */
    MongoExtensionByteView getByteView() const {
        return _byteContainer.bytes.view;
    }

    MongoExtensionByteContainerType type() const {
        return _byteContainer.type;
    }

    const CapabilityVersion& getCapabilityVersion() const {
        return _capability;
    }

    bool isEmpty() const {
        return isEmptyByteContainer(_byteContainer);
    }

    // Whether the container has no bytes that can be parsed as a BSON document. In addition to
    // genuinely empty containers, this also returns true for invalid byte views (null data with a
    // non-zero length, or a non-null pointer with len 0) that must not be dereferenced.
    static bool isEmptyByteContainer(const ::MongoExtensionByteContainer& container) {
        switch (container.type) {
            case MongoExtensionByteContainerType::kByteView:
                return container.bytes.view.data == nullptr || container.bytes.view.len == 0;
            case MongoExtensionByteContainerType::kByteBuf:
                return container.bytes.buf == nullptr;
        }
        MONGO_UNREACHABLE_TASSERT(11390601);
    }

private:
    MongoExtensionByteContainer _byteContainer;
    const CapabilityVersion _capability;
};

/**
 * ExtensionBSONObj is a helper class used in the context of ExtensionGetNextResult. It is
 * responsible for constructing a BSONObj from a provided ::MongoExtensionByteContainer.
 *
 * If the ExtensionBSONObj is constructed with a container that held a byte buf, ownership of the
 * byte buf is transferred to the ExtensionBSONObj instance, and a BSONObj is constructed from its
 * view.
 *
 * If the ExtensionBSONObj is constructed with a container that held a view, the view must be
 * guaranteed to remain stable for the entire lifetime of this object. In the typical extension
 * doGetNext() case, the view is kept stable by the extension until the subsequent doGetNext() call.
 */
class ExtensionBSONObj {
public:
    explicit ExtensionBSONObj() = default;

    // Move-only semantics due to ByteBufHandle.
    ExtensionBSONObj(const ExtensionBSONObj&) = delete;
    ExtensionBSONObj& operator=(const ExtensionBSONObj&) = delete;
    ExtensionBSONObj(ExtensionBSONObj&& other)
        : _holder(std::move(other._holder)), _bson(std::move(other._bson)) {
        other._holder = ::MongoExtensionByteView{nullptr, 0};
    }

    ExtensionBSONObj& operator=(ExtensionBSONObj&& other) {
        _holder = std::move(other._holder);
        other._holder = ::MongoExtensionByteView{nullptr, 0};
        _bson = std::move(other._bson);
        return *this;
    }

    // This returned BSONObj is never owned, since it's created from the _holder.
    // Therefore, if somebody requires an owned copy, they should make it explicitly.
    BSONObj getUnownedBSONObj() const {
        return _bson;
    }

    // This static method is used to instantiate an ExtensionBSONObj from an existing BSONObj,
    // where the BSONObj can't be guaranteed to remain stable for the lifetime of the new
    // ExtensionGetNextResult. In this case, we allocate a new ByteBuf from which we can issue a
    // BSONObj as a view. It is primarily used from our tests.
    static ExtensionBSONObj makeAsByteBuf(const BSONObj& bsonObj,
                                          const mongo::extension::CapabilityVersion& capability =
                                              CapabilityVersion::legacyCapability()) {
        return ExtensionBSONObj(ExtensionByteBufHandle(new ByteBuf(bsonObj), capability));
    }

    // This static method is used to instantiate an ExtensionBSONObj from an existing BSONObj,
    // where the BSONObj is guaranteed to remain valid for the lifetime of the object
    // externally. This means, even if the passed BSONObj was owned, the lifetime is not
    // extended by this object. A typical example would be an ExecAggStage that guarantees to keep
    // the last GetNextResult valid until the subsequent getNext() call.
    static ExtensionBSONObj makeAsByteView(const BSONObj& bsonObj) {
        return ExtensionBSONObj(objAsByteView(bsonObj));
    }

    // This static method is used to instantiate an ExtensionBSONObj from a
    // MongoExtensionByteContainer.
    static ExtensionBSONObj makeFromByteContainer(GuardedByteContainer&& container) {
        switch (container.type()) {
            case kByteBuf:
                return ExtensionBSONObj(container.releaseByteBuf());
            case kByteView:
                return ExtensionBSONObj(container.getByteView());
        }
        MONGO_UNREACHABLE_TASSERT(11357805);
    }

    // Converts this ExtensionBSONObj to a ::MongoExtensionByteContainer, transferring ownership of
    // resources where applicable.
    void toByteContainer(::MongoExtensionByteContainer& outputContainer) {
        _bson = BSONObj();

        std::visit(
            [&](auto&& holder) {
                using T = std::decay_t<decltype(holder)>;

                if constexpr (std::is_same_v<T, ExtensionByteBufHandle>) {
                    if (holder.isValid()) {
                        outputContainer.type = MongoExtensionByteContainerType::kByteBuf;
                        outputContainer.bytes.buf = holder.release();
                    } else {
                        // Treat invalid handle as an empty view.
                        outputContainer.type = MongoExtensionByteContainerType::kByteView;
                        outputContainer.bytes.view = ::MongoExtensionByteView{nullptr, 0};
                    }
                } else if constexpr (std::is_same_v<T, ::MongoExtensionByteView>) {
                    outputContainer.type = MongoExtensionByteContainerType::kByteView;
                    outputContainer.bytes.view = holder;
                } else {
                    tasserted(11357804, "ExtensionBSONObj's holder was invalid");
                }
            },
            _holder);
    }

private:
    explicit ExtensionBSONObj(::MongoExtensionByteView view)
        : _holder(view), _bson(bsonObjFromByteView(view)) {
        // Make ExtensionBSONObj with a provided ByteView. ByteView must be guaranteed
        // to be kept consistent/valid until next getNext() is called. This is only used in
        // scenarios in which the extension guarantees to keep view valid for us.
    }

    explicit ExtensionBSONObj(ExtensionByteBufHandle&& bufHandle) {
        if (bufHandle.isValid()) {
            _bson = bsonObjFromByteView(bufHandle->getByteView());
            _holder = std::move(bufHandle);
        }
    }

    std::variant<ExtensionByteBufHandle, ::MongoExtensionByteView> _holder{
        ::MongoExtensionByteView{nullptr, 0}};
    // This BSON is never owned. If anyone needs an owned copy of the BSON, they
    // must create an owned copy themselves.
    BSONObj _bson = BSONObj();
};

/**
 * GetNextCode contains all possible ::MongoExtensionGetNextResultCode values.
 */
enum class GetNextCode { kAdvanced, kEOF, kPauseExecution };

/**
 * GuardedGetNextResult guards both byte containers of a ::MongoExtensionGetNextResult, so that any
 * byte buf the extension transferred to the host is reclaimed on every exit path, not just the
 * kAdvanced one that consumes it.
 *
 * The guard copies the result code and its guarded containers copy their own
 * ::MongoExtensionByteContainers, so it holds no reference to the caller's
 * ::MongoExtensionGetNextResult and may outlive it. Note that a container wrapping a kByteView
 * points at memory owned by the extension, which only guarantees that view stays stable until the
 * next getNext() call; that contract is independent of either guard's lifetime.
 */
class GuardedGetNextResult {
public:
    explicit GuardedGetNextResult(::MongoExtensionGetNextResult& getNextResult,
                                  CapabilityVersion capability)
        : _code(getNextResult.code),
          _guardedDocContainer(getNextResult.resultDocument, capability),
          _guardedMetadataContainer(getNextResult.resultMetadata, capability) {}

    ~GuardedGetNextResult() noexcept {}

    ::MongoExtensionGetNextResultCode code() const {
        return _code;
    }

    /**
     * releaseDocument() and releaseMetadata() both hand the guarded container off to a sink,
     * typically ExtensionBSONObj::makeFromByteContainer(). These return an rvalue reference rather
     * than a value so the sink consumes the member in place, with no intervening move construction.
     * The GuardedGetNextResult must outlive the call.
     */
    GuardedByteContainer&& releaseDocument() {
        return std::move(_guardedDocContainer);
    }

    GuardedByteContainer&& releaseMetadata() {
        return std::move(_guardedMetadataContainer);
    }

    bool hasDocument() const {
        return !_guardedDocContainer.isEmpty();
    }

    bool hasMetadata() const {
        return !_guardedMetadataContainer.isEmpty();
    }

private:
    const ::MongoExtensionGetNextResultCode _code;
    GuardedByteContainer _guardedDocContainer;
    GuardedByteContainer _guardedMetadataContainer;
};

/**
 * ExtensionGetNextResult contains methods to set the state of the ExtensionGetNextResult to
 * reflect that of an advanced, paused execution, or eof state. Wrapper for a getNext() result
 * that maps to an ExtensionGetNextResult.
 */
struct ExtensionGetNextResult {
    GetNextCode code{GetNextCode::kEOF};
    boost::optional<ExtensionBSONObj> resultDocument{boost::none};
    boost::optional<ExtensionBSONObj> resultMetadata{boost::none};

    // Make an "advanced" ExtensionGetNextResult with the provided result document.
    static ExtensionGetNextResult advanced(ExtensionBSONObj&& extDocumentBsonObj) {
        return {.code = GetNextCode::kAdvanced, .resultDocument = std::move(extDocumentBsonObj)};
    }

    // Make an "advanced" ExtensionGetNextResult with the provided result document and metadata.
    static ExtensionGetNextResult advanced(ExtensionBSONObj&& extDocumentBsonObj,
                                           ExtensionBSONObj&& extMetadataBsonObj) {
        return {.code = GetNextCode::kAdvanced,
                .resultDocument = std::move(extDocumentBsonObj),
                .resultMetadata = std::move(extMetadataBsonObj)};
    }

    static ExtensionGetNextResult pauseExecution() {
        return {.code = GetNextCode::kPauseExecution};
    }

    static ExtensionGetNextResult eof() {
        return {.code = GetNextCode::kEOF};
    }

    /*
     * Create an ExtensionGetNextResult from the provided ::MongoExtensionGetNextResult.
     * The function requires resultDocument and always includes it in the returned result.
     * resultMetadata is optional — if null, the returned result contains only the document.
     */
    static ExtensionGetNextResult makeAdvancedFromApiResult(GuardedGetNextResult&& apiResult) {
        if (!apiResult.hasDocument()) {
            // An Advanced result must carry a valid result document; an empty/dangling byte view
            // (e.g. Rust Vec::as_ptr() on an empty Vec) is a contract violation. Surface it as a
            // query-level error instead of building a BSONObj from it.
            uasserted(ErrorCodes::ExtensionSerializationError,
                      "Extension returned kAdvanced with an empty result document");
        }

        // send back metadata only if present
        return !apiResult.hasMetadata()
            ? advanced(ExtensionBSONObj::makeFromByteContainer(apiResult.releaseDocument()))
            : advanced(ExtensionBSONObj::makeFromByteContainer(apiResult.releaseDocument()),
                       ExtensionBSONObj::makeFromByteContainer(apiResult.releaseMetadata()));
    }

    /**
     * Instantiates a ExtensionGetNextResult from the provided ::MongoExtensionGetNextResult.
     * Sets the code and results of the ExtensionGetNextResult accordingly. If the
     * MongoExtensionGetNextResult struct has an invalid code, asserts in that case.
     * 'capability' is the version negotiated with the extension, used to wrap any byte buffers
     * the extension transferred.
     */
    static ExtensionGetNextResult makeFromApiResult(::MongoExtensionGetNextResult& apiResult,
                                                    const CapabilityVersion& capability) {
        GuardedGetNextResult guardedResult(apiResult, capability);
        ExtensionGetNextResult result;
        switch (guardedResult.code()) {
            case ::MongoExtensionGetNextResultCode::kAdvanced: {
                result =
                    ExtensionGetNextResult::makeAdvancedFromApiResult(std::move(guardedResult));
                break;
            }
            case ::MongoExtensionGetNextResultCode::kPauseExecution: {
                result = ExtensionGetNextResult::pauseExecution();
                break;
            }
            case ::MongoExtensionGetNextResultCode::kEOF: {
                result = ExtensionGetNextResult::eof();
                break;
            }
            default:
                tasserted(ErrorCodes::ExtensionError,
                          str::stream() << "Invalid MongoExtensionGetNextResultCode: "
                                        << guardedResult.code());
        }
        return result;
    }

    /**
     * Populates a ::MongoExtensionGetNextResult struct with this ExtensionGetNextResult's code
     * and internal results. Transfers ownership of any resources out of this instance and into
     * the apiResult. Asserts that we were provided with a valid getNextResult code. Asserts if
     * the ExtensionGetNextResult doesn't have a value for the result when it's expected or does
     * have a value for a result when it's not expected.
     */
    void toApiResult(::MongoExtensionGetNextResult& apiResult) {
        switch (code) {
            case GetNextCode::kAdvanced: {
                apiResult.code = ::MongoExtensionGetNextResultCode::kAdvanced;
                _toAdvancedApiResult(apiResult);
                break;
            }
            case GetNextCode::kPauseExecution: {
                tassert(ErrorCodes::ExtensionError,
                        str::stream()
                            << "If the ExtensionGetNextResult code is kPauseExecution, then "
                               "there are currently no results to return so "
                               "ExtensionGetNextResult shouldn't have a result. In this case, "
                               "the following result was returned: "
                            << resultDocument->getUnownedBSONObj(),
                        !resultDocument.has_value());
                apiResult.code = ::MongoExtensionGetNextResultCode::kPauseExecution;
                apiResult.resultDocument = createEmptyByteContainer();
                apiResult.resultMetadata = createEmptyByteContainer();
                break;
            }
            case GetNextCode::kEOF: {
                tassert(ErrorCodes::ExtensionError,
                        str::stream()
                            << "If the ExtensionGetNextResult code is kEOF, then there are no "
                               "results to return so ExtensionGetNextResult shouldn't have a "
                               "result. In this case, the following result was returned: "
                            << resultDocument->getUnownedBSONObj(),
                        !resultDocument.has_value());
                apiResult.code = ::MongoExtensionGetNextResultCode::kEOF;
                apiResult.resultDocument = createEmptyByteContainer();
                apiResult.resultMetadata = createEmptyByteContainer();
                break;
            }
            default:
                tasserted(10956804,
                          str::stream() << "Invalid GetNextCode: " << static_cast<int>(code));
        }
    }

private:
    // Internal helper for populating an output ::MongoExtensionGetNextResult.
    void _toAdvancedApiResult(::MongoExtensionGetNextResult& outputResult) {
        tassert(ErrorCodes::ExtensionError,
                "If the ExtensionGetNextResult code is kAdvanced, then ExtensionGetNextResult "
                "should have a result to return.",
                resultDocument.has_value());
        resultDocument->toByteContainer(outputResult.resultDocument);
        if (resultMetadata.has_value()) {
            resultMetadata->toByteContainer(outputResult.resultMetadata);
        } else {
            outputResult.resultMetadata = createEmptyByteContainer();
        }
    }
};

inline ::MongoExtensionGetNextResult createDefaultExtensionGetNext() {
    return {.code = ::MongoExtensionGetNextResultCode::kEOF,
            .resultDocument = createEmptyByteContainer(),
            .resultMetadata = createEmptyByteContainer()};
}
}  // namespace mongo::extension
