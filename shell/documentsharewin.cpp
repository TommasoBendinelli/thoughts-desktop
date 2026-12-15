// SPDX-License-Identifier: GPL-2.0-or-later
// Windows' share panel for a file, as a desktop app reaches it: IDataTransferManagerInterop gives
// the window's DataTransferManager and shows the panel; its DataRequested event fills the
// DataPackage with the file, looked up as a StorageFile while the panel waits (a deferral).
#include "documentsharewin.h"

#include <windows.h>

#include <roapi.h>
#include <shobjidl_core.h>
#include <windows.applicationmodel.datatransfer.h>
#include <windows.foundation.collections.h>
#include <windows.storage.h>
#include <wrl/client.h>
#include <wrl/event.h>
#include <wrl/implements.h>
#include <wrl/wrappers/corewrappers.h>

#include <map>
#include <utility>

namespace
{

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;
using Microsoft::WRL::WinRt;
using Microsoft::WRL::Wrappers::HStringReference;
namespace Collections = ABI::Windows::Foundation::Collections;
namespace DataTransfer = ABI::Windows::ApplicationModel::DataTransfer;
namespace Foundation = ABI::Windows::Foundation;
namespace Storage = ABI::Windows::Storage;

HStringReference reference(const std::wstring &text)
{
    return HStringReference(text.c_str(), static_cast<unsigned int>(text.size()));
}

// The one file, as the collection SetStorageItemsReadOnly takes.
class OneItemIterator : public RuntimeClass<RuntimeClassFlags<WinRt>, Collections::IIterator<Storage::IStorageItem *>>
{
    InspectableClass(L"Windows.Foundation.Collections.IIterator`1<Windows.Storage.IStorageItem>", BaseTrust)

public:
    explicit OneItemIterator(ComPtr<Storage::IStorageItem> item)
        : m_item(std::move(item))
    {
    }

    IFACEMETHODIMP get_Current(Storage::IStorageItem **current) override
    {
        if (!current) return E_POINTER;
        *current = nullptr;
        if (!m_item) return E_BOUNDS;
        return m_item.CopyTo(current);
    }

    IFACEMETHODIMP get_HasCurrent(boolean *hasCurrent) override
    {
        if (!hasCurrent) return E_POINTER;
        *hasCurrent = m_item ? TRUE : FALSE;
        return S_OK;
    }

    IFACEMETHODIMP MoveNext(boolean *hasCurrent) override
    {
        m_item.Reset();
        return get_HasCurrent(hasCurrent);
    }

    IFACEMETHODIMP GetMany(unsigned int capacity, Storage::IStorageItem **items, unsigned int *actual) override
    {
        if (!actual) return E_POINTER;
        *actual = 0;
        if (capacity == 0 || !m_item) return S_OK;
        if (!items) return E_POINTER;
        *items = m_item.Detach();
        *actual = 1;
        return S_OK;
    }

private:
    ComPtr<Storage::IStorageItem> m_item;
};

class OneItem : public RuntimeClass<RuntimeClassFlags<WinRt>, Collections::IIterable<Storage::IStorageItem *>>
{
    InspectableClass(L"Windows.Foundation.Collections.IIterable`1<Windows.Storage.IStorageItem>", BaseTrust)

public:
    explicit OneItem(ComPtr<Storage::IStorageItem> item)
        : m_item(std::move(item))
    {
    }

    IFACEMETHODIMP First(Collections::IIterator<Storage::IStorageItem *> **first) override
    {
        if (!first) return E_POINTER;
        *first = nullptr;
        ComPtr<OneItemIterator> iterator = Make<OneItemIterator>(m_item);
        if (!iterator) return E_OUTOFMEMORY;
        *first = iterator.Detach();
        return S_OK;
    }

private:
    ComPtr<Storage::IStorageItem> m_item;
};

// The DataRequested handler each window has while its panel is asked for: one at a time, so a
// second Share does not fill the panel twice.
std::map<HWND, EventRegistrationToken> &handlers()
{
    static auto *registered = new std::map<HWND, EventRegistrationToken>;
    return *registered;
}

void forget(DataTransfer::IDataTransferManager *manager, HWND window)
{
    auto &registered = handlers();
    const auto found = registered.find(window);
    if (found == registered.end()) return;
    manager->remove_DataRequested(found->second);
    registered.erase(found);
}

// Fills the panel's request: its title at once, the file once Windows found it. DataRequest,
// DataPackage and DataRequestDeferral are agile, so the lookup's answer may use them from any thread.
HRESULT fill(DataTransfer::IDataRequestedEventArgs *args, const std::wstring &path, const std::wstring &title)
{
    ComPtr<DataTransfer::IDataRequest> request;
    HRESULT result = args->get_Request(&request);
    if (FAILED(result)) return result;
    ComPtr<DataTransfer::IDataPackage> package;
    result = request->get_Data(&package);
    if (FAILED(result)) return result;
    ComPtr<DataTransfer::IDataPackagePropertySet> properties;
    result = package->get_Properties(&properties);
    if (FAILED(result)) return result;
    // The panel shows nothing without a title.
    result = properties->put_Title(reference(title).Get());
    if (FAILED(result)) return result;

    static constexpr wchar_t missing[] = L"The PDF could not be opened.";
    ComPtr<Storage::IStorageFileStatics> files;
    result = RoGetActivationFactory(HStringReference(RuntimeClass_Windows_Storage_StorageFile).Get(), __uuidof(Storage::IStorageFileStatics),
                                    reinterpret_cast<void **>(files.GetAddressOf()));
    ComPtr<Foundation::IAsyncOperation<Storage::StorageFile *>> lookup;
    if (SUCCEEDED(result)) result = files->GetFileFromPathAsync(reference(path).Get(), &lookup);
    if (FAILED(result)) return request->FailWithDisplayText(HStringReference(missing).Get());
    ComPtr<DataTransfer::IDataRequestDeferral> deferral;
    result = request->GetDeferral(&deferral);
    if (FAILED(result)) return result;
    return lookup->put_Completed(Callback<Foundation::IAsyncOperationCompletedHandler<Storage::StorageFile *>>(
                                     [request, package, deferral](Foundation::IAsyncOperation<Storage::StorageFile *> *operation, Foundation::AsyncStatus status) -> HRESULT {
                                         ComPtr<Storage::IStorageFile> file;
                                         ComPtr<Storage::IStorageItem> item;
                                         ComPtr<OneItem> items;
                                         const bool found = status == Foundation::AsyncStatus::Completed && SUCCEEDED(operation->GetResults(&file)) && file
                                             && SUCCEEDED(file.As(&item));
                                         if (found) items = Make<OneItem>(item);
                                         if (!items || FAILED(package->SetStorageItemsReadOnly(items.Get()))) {
                                             request->FailWithDisplayText(HStringReference(missing).Get());
                                         }
                                         deferral->Complete();
                                         return S_OK;
                                     })
                                     .Get());
}

}

namespace Thoughts::WindowsShare
{

bool shareFile(HWND window, const std::wstring &path, const std::wstring &title)
{
    if (!window || path.empty()) return false;
    ComPtr<IDataTransferManagerInterop> interop;
    if (FAILED(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_ApplicationModel_DataTransfer_DataTransferManager).Get(), __uuidof(IDataTransferManagerInterop),
                                      reinterpret_cast<void **>(interop.GetAddressOf())))) {
        return false;
    }
    ComPtr<DataTransfer::IDataTransferManager> manager;
    if (FAILED(interop->GetForWindow(window, __uuidof(DataTransfer::IDataTransferManager), reinterpret_cast<void **>(manager.GetAddressOf()))) || !manager) {
        return false;
    }
    // A panel asked for earlier that never asked for its data.
    forget(manager.Get(), window);
    const std::wstring shownTitle = title.empty() ? path.substr(path.find_last_of(L"\\/") + 1) : title;
    auto handler = Callback<Foundation::ITypedEventHandler<DataTransfer::DataTransferManager *, DataTransfer::DataRequestedEventArgs *>>(
        [window, path, shownTitle](DataTransfer::IDataTransferManager *sender, DataTransfer::IDataRequestedEventArgs *args) -> HRESULT {
            // Once: the next Share brings its own file.
            if (sender) forget(sender, window);
            return args ? fill(args, path, shownTitle) : E_POINTER;
        });
    if (!handler) return false;
    EventRegistrationToken token {};
    if (FAILED(manager->add_DataRequested(handler.Get(), &token))) return false;
    handlers()[window] = token;
    if (FAILED(interop->ShowShareUIForWindow(window))) {
        forget(manager.Get(), window);
        return false;
    }
    return true;
}

}
