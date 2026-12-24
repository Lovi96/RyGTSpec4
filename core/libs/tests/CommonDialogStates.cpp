// FIX-RT-171: the web browser and message dialogs' states: a title may initialize, open, read the result and
// terminate, and a call in the wrong order gets the common dialog's error code. None of them throws:
// an exception from an exported function ends the game (GT7 closed on leaving a web page).
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"
#include <cstdint>
#include <cstdio>
#include <cstring>

extern "C" {
int APS5_VABI sceWebBrowserDialogInitialize(void);
int APS5_VABI sceWebBrowserDialogTerminate(void);
int APS5_VABI sceWebBrowserDialogClose(void);
int APS5_VABI sceWebBrowserDialogGetResult(void* result);
int APS5_VABI sceWebBrowserDialogOpen(const void* param);
int APS5_VABI sceWebBrowserDialogUpdateStatus(void);

int APS5_VABI sceMsgDialogInitialize(void);
int APS5_VABI sceMsgDialogTerminate(void);
int APS5_VABI sceMsgDialogGetResult(MsgDialogResult* result);
int APS5_VABI sceMsgDialogOpen(const void* param);
int APS5_VABI sceMsgDialogUpdateStatus(void);
}

namespace {
constexpr int STATUS_NONE = 0;
constexpr int STATUS_INITIALIZED = 1;
constexpr int STATUS_FINISHED = 3;
constexpr int ERROR_NOT_INITIALIZED = static_cast<int>(0x80B80003u);
constexpr int ERROR_ALREADY_INITIALIZED = static_cast<int>(0x80B80004u);
constexpr int ERROR_NOT_FINISHED = static_cast<int>(0x80B80005u);
constexpr int ERROR_ARG_NULL = static_cast<int>(0x80B8000Du);
constexpr int RESULT_OK = 0;
constexpr int RESULT_USER_CANCELED = 1;

int failures = 0;

void ExpectEqual(int actual, int expected, const char* dialog, const char* expression, int line) {
    if (actual == expected) return;
    std::printf("FAIL line %d: %s %s = 0x%x, expected 0x%x\n", line, dialog, expression,
                static_cast<unsigned>(actual), static_cast<unsigned>(expected));
    ++failures;
}

// Both dialogs behind the same calls; Result gives the result field through `value`.
struct WebBrowser {
    static constexpr const char* Name = "web browser dialog";
    static constexpr int ExpectedResult = RESULT_USER_CANCELED;
    static int Initialize() { return sceWebBrowserDialogInitialize(); }
    static int Open(const void* param) { return sceWebBrowserDialogOpen(param); }
    static int Status() { return sceWebBrowserDialogUpdateStatus(); }
    static int Terminate() { return sceWebBrowserDialogTerminate(); }
    static int NullResult() { return sceWebBrowserDialogGetResult(nullptr); }
    static int Result(int& value) {
        alignas(8) unsigned char result[256] = {};
        const int code = sceWebBrowserDialogGetResult(result);
        std::memcpy(&value, result, sizeof(value));
        return code;
    }
};

struct Message {
    static constexpr const char* Name = "message dialog";
    static constexpr int ExpectedResult = RESULT_OK;
    static int Initialize() { return sceMsgDialogInitialize(); }
    static int Open(const void* param) { return sceMsgDialogOpen(param); }
    static int Status() { return sceMsgDialogUpdateStatus(); }
    static int Terminate() { return sceMsgDialogTerminate(); }
    static int NullResult() { return sceMsgDialogGetResult(nullptr); }
    static int Result(int& value) {
        MsgDialogResult result{};
        result.result = -1;
        const int code = sceMsgDialogGetResult(&result);
        value = result.result;
        return code;
    }
};

#define CHECK_EQ(actual, expected) ExpectEqual((actual), (expected), Dialog::Name, #actual, __LINE__)

template <typename Dialog>
void TestStates() {
    const unsigned char param[256] = {};
    int value = -1;

    // Nothing initialized yet.
    CHECK_EQ(Dialog::Status(), STATUS_NONE);
    CHECK_EQ(Dialog::Terminate(), ERROR_NOT_INITIALIZED);
    CHECK_EQ(Dialog::Open(param), ERROR_NOT_INITIALIZED);
    CHECK_EQ(Dialog::Result(value), ERROR_NOT_INITIALIZED);
    CHECK_EQ(Dialog::Status(), STATUS_NONE);

    // Initialized, never opened.
    CHECK_EQ(Dialog::Initialize(), 0);
    CHECK_EQ(Dialog::Initialize(), ERROR_ALREADY_INITIALIZED);
    CHECK_EQ(Dialog::Status(), STATUS_INITIALIZED);
    CHECK_EQ(Dialog::Result(value), ERROR_NOT_FINISHED);
    CHECK_EQ(Dialog::Open(nullptr), ERROR_ARG_NULL);
    CHECK_EQ(Dialog::Status(), STATUS_INITIALIZED);
    CHECK_EQ(Dialog::Terminate(), 0);
    CHECK_EQ(Dialog::Status(), STATUS_NONE);

    // The whole sequence, twice: a terminated dialog can be used again.
    for (int round = 0; round < 2; ++round) {
        CHECK_EQ(Dialog::Initialize(), 0);
        CHECK_EQ(Dialog::Open(param), 0);
        CHECK_EQ(Dialog::Status(), STATUS_FINISHED);
        CHECK_EQ(Dialog::Initialize(), ERROR_ALREADY_INITIALIZED);
        CHECK_EQ(Dialog::Status(), STATUS_FINISHED);
        CHECK_EQ(Dialog::NullResult(), ERROR_ARG_NULL);
        value = -1;
        CHECK_EQ(Dialog::Result(value), 0);
        CHECK_EQ(value, Dialog::ExpectedResult);
        CHECK_EQ(Dialog::Terminate(), 0);
        CHECK_EQ(Dialog::Status(), STATUS_NONE);
        CHECK_EQ(Dialog::Terminate(), ERROR_NOT_INITIALIZED);
    }

    // Terminated without reading the result.
    CHECK_EQ(Dialog::Initialize(), 0);
    CHECK_EQ(Dialog::Open(param), 0);
    CHECK_EQ(Dialog::Terminate(), 0);
    CHECK_EQ(Dialog::Status(), STATUS_NONE);
}

void TestWebBrowserClose() {
    using Dialog = WebBrowser;
    const unsigned char param[256] = {};
    CHECK_EQ(sceWebBrowserDialogClose(), ERROR_NOT_INITIALIZED);
    CHECK_EQ(Dialog::Initialize(), 0);
    CHECK_EQ(Dialog::Open(param), 0);
    CHECK_EQ(sceWebBrowserDialogClose(), 0);
    CHECK_EQ(Dialog::Terminate(), 0);
}
}

int main() {
    TestStates<WebBrowser>();
    TestStates<Message>();
    TestWebBrowserClose();
    std::printf(failures == 0 ? "common dialog states: ok\n" : "common dialog states: %d failed\n", failures);
    return failures == 0 ? 0 : 1;
}
