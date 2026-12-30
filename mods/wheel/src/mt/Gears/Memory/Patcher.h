#pragma once
#include "NativeMemory.hpp"
#include "PatternInfo.h"
#include "../Util/Logger.hpp"
#include "../Util/Strings.hpp"
#include <Windows.h>
#include <cstring>
#include <functional>
#include <string>
#include <utility>

namespace MemoryPatcher {
inline bool WriteProtectedMemory(uintptr_t address, const void* data, size_t size) {
    DWORD oldProtect = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(address), size, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(address), data, size);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<const void*>(address), size);
    DWORD unused = 0;
    VirtualProtect(reinterpret_cast<void*>(address), size, oldProtect, &unused);
    return true;
}

inline bool FillProtectedMemory(uintptr_t address, uint8_t value, size_t size) {
    DWORD oldProtect = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(address), size, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        return false;
    }
    std::memset(reinterpret_cast<void*>(address), value, size);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<const void*>(address), size);
    DWORD unused = 0;
    VirtualProtect(reinterpret_cast<void*>(address), size, oldProtect, &unused);
    return true;
}
// simple NOP patcher
class Patcher {
public:
    Patcher(std::string name, PatternInfo& pattern, bool verbose)
        : mName(std::move(name))
        , mPattern(pattern)
        , mVerbose(verbose)
        , mMaxAttempts(4)
        , mAttempts(0)
        , mPatched(false)
        , mAddress(0)
        , mTemp(0) { }

    Patcher(std::string name, PatternInfo& pattern) 
        : Patcher(std::move(name), pattern, false) { }

    virtual ~Patcher() {
        if (Patched()) {
            logger.Write(DEBUG, "Patcher '%s' d'tor cleanup", mName.c_str());
            Restore();
        }
    }

    virtual bool Patch() {
        if (mAttempts > mMaxAttempts) {
            return false;
        }

        if (mPatched) {
            if (mVerbose) logger.Write(DEBUG, "[Patch] [%s] Already patched", mName.c_str());
            return true;
        }

        mTemp = Apply();

        if (mTemp) {
            mAddress = mTemp;
            mPatched = true;
            mAttempts = 0;

            if (mVerbose) {
                std::string bytes = ByteArrayToString(mPattern.Data.data(), mPattern.Data.size());
                logger.Write(DEBUG, "[Patch] [%s] Patch success, original code: %s", mName.c_str(), bytes.c_str());
            }
            return true;
        }

        logger.Write(ERROR, "[Patch] [%s] Patch failed", mName.c_str());
        mAttempts++;

        if (mAttempts > mMaxAttempts) {
            logger.Write(ERROR, "[Patch] [%s] Patch attempt limit exceeded", mName.c_str());
            logger.Write(ERROR, "[Patch] [%s] Patching disabled", mName.c_str());
        }
        return false;
    }

    virtual bool Restore() {
        if (mVerbose)
            logger.Write(DEBUG, "[Patch] [%s] Restoring instructions", mName.c_str());

        if (!mPatched) {
            if (mVerbose)
                logger.Write(DEBUG, "[Patch] [%s] Already restored/intact", mName.c_str());
            return true;
        }

        if (mAddress) {
            if (!WriteProtectedMemory(mAddress, mPattern.Data.data(), mPattern.Data.size())) {
                logger.Write(ERROR, "[Patch] [%s] VirtualProtect failed on restore", mName.c_str());
                return false;
            }
            mAddress = 0;
            mPatched = false;
            mAttempts = 0;

            if (mVerbose) {
                logger.Write(DEBUG, "[Patch] [%s] Restore success", mName.c_str());
            }
            return true;
        }

        logger.Write(ERROR, "[Patch] [%s] restore failed", mName.c_str());
        return false;
    }

    uintptr_t Test() const {
        auto addr = mem::FindPattern(mPattern.Pattern, mPattern.Mask);
        if (addr)
            logger.Write(DEBUG, "[Patch] Test: [%s] found at 0x%p", mName.c_str(), addr);
        else
            logger.Write(ERROR, "[Patch] Test: [%s] not found", mName.c_str());

        return addr;
    }

    bool Patched() const {
        return mPatched;
    }

protected:
    const std::string mName;
    PatternInfo& mPattern;
    bool mVerbose;

    const int mMaxAttempts;
    int mAttempts;
    bool mPatched;
    uintptr_t mAddress;
    uintptr_t mTemp;

    virtual uintptr_t Apply() {
        uintptr_t address;
        if (mTemp != NULL) {
            address = mTemp;
        }
        else {
            address = mem::FindPattern(mPattern.Pattern, mPattern.Mask);
            if (address) {
                address += mPattern.Offset;
                logger.Write(DEBUG, "[Patch] [%s] found at 0x%p", mName.c_str(), address);
            }
            else {
                logger.Write(ERROR, "[Patch] [%s] not found", mName.c_str());
            }
        }

        if (address) {
            std::memcpy(mPattern.Data.data(), reinterpret_cast<void*>(address), mPattern.Data.size());
            if (!FillProtectedMemory(address, 0x90, mPattern.Data.size())) {
                logger.Write(ERROR, "[Patch] [%s] VirtualProtect failed", mName.c_str());
                return 0;
            }
        }
        return address;
    }
};

// TODO: Can probably be removed when mPattern.Data makes more sense later?
class PatcherJmp : public Patcher {
public:
    PatcherJmp(const std::string& name, PatternInfo& pattern, bool verbose)
        : Patcher(name, pattern, verbose) {}

    PatcherJmp(const std::string& name, PatternInfo& pattern)
        : Patcher(name, pattern) {}

protected:
    uintptr_t Apply() override {
        uintptr_t address;
        if (mTemp != NULL) {
            address = mTemp;
        }
        else {
            address = mem::FindPattern(mPattern.Pattern, mPattern.Mask);
            if (address) {
                address += mPattern.Offset;
                logger.Write(DEBUG, "[Patch] [%s] found at 0x%p", mName.c_str(), address);
            }
            else {
                logger.Write(ERROR, "[Patch] [%s] not found", mName.c_str());
            }
        }

        if (address) {
            uint8_t instrArr[6] =
            { 0xE9, 0x00, 0x00, 0x00, 0x00, 0x90 };               // make preliminary instruction: JMP to <adrr>
            int32_t origSteerInstrDest = 0;

            std::memcpy(mPattern.Data.data(), reinterpret_cast<void*>(address), 6); // save whole orig instruction
            std::memcpy(&origSteerInstrDest, reinterpret_cast<void*>(address + 2), 4);    // save the address it writes to
            origSteerInstrDest += 1;                                // 6-byte Jcc -> 5-byte JMP rel32 + NOP
            std::memcpy(instrArr + 1, &origSteerInstrDest, 4);      // use saved address in new instruction
            if (!WriteProtectedMemory(address, instrArr, 6)) {      // patch with new fixed instruction
                logger.Write(ERROR, "[Patch] [%s] VirtualProtect failed", mName.c_str());
                return 0;
            }

            return address;
        }
        return 0;
    }
};

class PatcherBytes : public Patcher {
public:
    PatcherBytes(const std::string& name, PatternInfo& pattern, bool verbose)
        : Patcher(name, pattern, verbose) {}

    PatcherBytes(const std::string& name, PatternInfo& pattern)
        : Patcher(name, pattern) {}

    void SetReplacement(std::vector<uint8_t> repl) {
        mReplacement = std::move(repl);
    }

    void SetReplacementBuilder(std::function<std::vector<uint8_t>(const uint8_t*, size_t)> builder) {
        mReplacementBuilder = std::move(builder);
    }

protected:
    std::vector<uint8_t> mReplacement;
    std::function<std::vector<uint8_t>(const uint8_t*, size_t)> mReplacementBuilder;

    uintptr_t Apply() override {
        uintptr_t address;
        if (mTemp != NULL) {
            address = mTemp;
        }
        else {
            address = mem::FindPattern(mPattern.Pattern, mPattern.Mask);
            if (address) {
                address += mPattern.Offset;
                logger.Write(DEBUG, "[Patch] [%s] found at 0x%p", mName.c_str(), address);
            }
            else {
                logger.Write(ERROR, "[Patch] [%s] not found", mName.c_str());
            }
        }

        if (address) {
            std::memcpy(mPattern.Data.data(), reinterpret_cast<void*>(address), mPattern.Data.size());
            bool ok = false;
            if (mReplacementBuilder) {
                std::vector<uint8_t> dynRepl = mReplacementBuilder(mPattern.Data.data(), mPattern.Data.size());
                if (dynRepl.size() == mPattern.Data.size()) {
                    ok = WriteProtectedMemory(address, dynRepl.data(), dynRepl.size());
                }
            }
            if (!ok) {
                ok = (mReplacement.size() == mPattern.Data.size())
                    ? WriteProtectedMemory(address, mReplacement.data(), mReplacement.size())
                    : FillProtectedMemory(address, 0x90, mPattern.Data.size());
            }
            if (!ok) {
                logger.Write(ERROR, "[Patch] [%s] VirtualProtect failed", mName.c_str());
                return 0;
            }
        }
        return address;
    }
};
}
