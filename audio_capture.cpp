#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define NOMINMAX
#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include "crow_all.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <gdiplus.h>
#include <winhttp.h>
#include <shellapi.h>
#include <iostream>
#include <fstream>
#include <vector>
#include <deque>
#include <thread>
#include <mutex>
#include <atomic>
#include <string>
#include <map>
#include <algorithm>
#include <cmath>

// Define WASAPI interface GUIDs to prevent link errors on MinGW
const CLSID CLSID_MMDeviceEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const IID IID_IMMDeviceEnumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
const IID IID_IAudioClient = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
const IID IID_IAudioCaptureClient = {0xC8ADBD64, 0xE71E, 0x48A0, {0xA4, 0xDE, 0x18, 0x5C, 0x3D, 0x2C, 0xD7, 0xA9}};
const GUID KSDATAFORMAT_SUBTYPE_IEEE_FLOAT = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

// Audio recording globals
std::atomic<bool> g_running(true);
std::deque<float> g_inputQueue;
std::vector<short> g_audioBuffer(960000, 0); // 16000 Hz * 60 seconds
size_t g_writeIdx = 0;
size_t g_totalSamples = 0;
std::mutex g_audioMutex;

double g_timeAcc = 0.0;
double g_resampleStep = 0.0;

// Server globals
std::string g_apiKey = "";
crow::SimpleApp* g_app = nullptr;

std::mutex g_sseMutex;
std::vector<crow::response*> g_sseClients;

const char* SYSTEM_INSTRUCTION = 
    "You are an expert online tutor and doubt clearing assistant. "
    "The user is studying online and has a doubt. "
    "You are provided with a screenshot of their screen and the last 1 minute of system audio from their lecture. "
    "First, analyze the screenshot and explain what is being displayed (diagrams, text, code, lecture slides). "
    "Second, transcribe and summarize the key points mentioned in the audio lecture. "
    "Third, synthesize both inputs to explain the concept clearly, resolve any potential confusion, and provide a step-by-step explanation. "
    "If the user asks follow-up questions, continue the chat as a helpful tutor.";

// WAV file structure
struct WavHeader {
    char riff[4] = {'R', 'I', 'F', 'F'};
    int32_t overallSize;
    char wave[4] = {'W', 'A', 'V', 'E'};
    char fmt_chunk_marker[4] = {'f', 'm', 't', ' '};
    int32_t length_of_fmt = 16;
    int16_t format_type = 1; // PCM
    int16_t channels = 1; // Mono
    int32_t sample_rate;
    int32_t byterate;
    int16_t block_align;
    int16_t bits_per_sample = 16;
    char data_chunk_header[4] = {'d', 'a', 't', 'a'};
    int32_t data_size;
};

// Config parser
std::map<std::string, std::string> ReadEnvFile(const std::string& filepath) {
    std::map<std::string, std::string> env;
    std::ifstream file(filepath);
    if (!file.is_open()) return env;
    std::string line;
    while (std::getline(file, line)) {
        if (line.empty() || line[0] == '#') continue;
        size_t pos = line.find('=');
        if (pos != std::string::npos) {
            std::string key = line.substr(0, pos);
            std::string value = line.substr(pos + 1);
            // Trim whitespace
            key.erase(0, key.find_first_not_of(" \t\r\n"));
            key.erase(key.find_last_not_of(" \t\r\n") + 1);
            value.erase(0, value.find_first_not_of(" \t\r\n"));
            value.erase(value.find_last_not_of(" \t\r\n") + 1);
            env[key] = value;
        }
    }
    return env;
}

UINT ParseModifiers(const std::string& modStr) {
    UINT modifiers = 0;
    if (modStr.find("MOD_CONTROL") != std::string::npos) modifiers |= MOD_CONTROL;
    if (modStr.find("MOD_SHIFT") != std::string::npos) modifiers |= MOD_SHIFT;
    if (modStr.find("MOD_ALT") != std::string::npos) modifiers |= MOD_ALT;
    if (modStr.find("MOD_WIN") != std::string::npos) modifiers |= MOD_WIN;
    return modifiers;
}

UINT ParseKey(const std::string& keyStr) {
    if (keyStr.length() == 1) {
        char c = keyStr[0];
        if (c >= 'a' && c <= 'z') return c - 'a' + 'A';
        return c;
    }
    if (keyStr == "F1") return VK_F1;
    if (keyStr == "F2") return VK_F2;
    if (keyStr == "F3") return VK_F3;
    if (keyStr == "F4") return VK_F4;
    if (keyStr == "F5") return VK_F5;
    if (keyStr == "F6") return VK_F6;
    if (keyStr == "F7") return VK_F7;
    if (keyStr == "F8") return VK_F8;
    if (keyStr == "F9") return VK_F9;
    if (keyStr == "F10") return VK_F10;
    if (keyStr == "F11") return VK_F11;
    if (keyStr == "F12") return VK_F12;
    return 'H'; // Default to H
}

// Resampler logic
void ProcessAudioQueue() {
    std::lock_guard<std::mutex> lock(g_audioMutex);
    while (g_inputQueue.size() >= 2) {
        if (g_timeAcc < g_inputQueue.size() - 1) {
            size_t idx = (size_t)g_timeAcc;
            double frac = g_timeAcc - idx;
            
            float val = g_inputQueue[idx] * (1.0f - (float)frac) + g_inputQueue[idx + 1] * (float)frac;
            
            if (val > 1.0f) val = 1.0f;
            if (val < -1.0f) val = -1.0f;
            
            short pcmVal = (short)(val * 32767.f);
            
            g_audioBuffer[g_writeIdx] = pcmVal;
            g_writeIdx = (g_writeIdx + 1) % g_audioBuffer.size();
            if (g_totalSamples < g_audioBuffer.size()) {
                g_totalSamples++;
            }
            
            g_timeAcc += g_resampleStep;
        } else {
            break;
        }
    }
    
    size_t popCount = (size_t)g_timeAcc;
    if (popCount > 0 && popCount <= g_inputQueue.size()) {
        g_inputQueue.erase(g_inputQueue.begin(), g_inputQueue.begin() + popCount);
        g_timeAcc -= popCount;
    }
}

// Audio capture thread function
void AudioCaptureThread() {
    CoInitialize(NULL);

    IMMDeviceEnumerator* pEnumerator = NULL;
    IMMDevice* pDevice = NULL;
    IAudioClient* pAudioClient = NULL;
    IAudioCaptureClient* pCaptureClient = NULL;
    WAVEFORMATEX* pwfx = NULL;

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&pEnumerator);
    if (FAILED(hr)) {
        std::cerr << "[Audio] CoCreateInstance failed: " << hr << std::endl;
        CoUninitialize();
        return;
    }

    hr = pEnumerator->GetDefaultAudioEndpoint(eRender, eConsole, &pDevice);
    if (FAILED(hr)) {
        std::cerr << "[Audio] GetDefaultAudioEndpoint failed: " << hr << std::endl;
        pEnumerator->Release();
        CoUninitialize();
        return;
    }

    hr = pDevice->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void**)&pAudioClient);
    if (FAILED(hr)) {
        std::cerr << "[Audio] Activate AudioClient failed: " << hr << std::endl;
        pDevice->Release();
        pEnumerator->Release();
        CoUninitialize();
        return;
    }

    hr = pAudioClient->GetMixFormat(&pwfx);
    if (FAILED(hr)) {
        std::cerr << "[Audio] GetMixFormat failed: " << hr << std::endl;
        pAudioClient->Release();
        pDevice->Release();
        pEnumerator->Release();
        CoUninitialize();
        return;
    }

    std::cout << "[Audio] System Audio Format: " << pwfx->nSamplesPerSec << " Hz, " 
              << pwfx->nChannels << " channels, " << pwfx->wBitsPerSample << " bits" << std::endl;
    
    g_resampleStep = (double)pwfx->nSamplesPerSec / 16000.0;

    bool isFloat = false;
    if (pwfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        isFloat = true;
    } else if (pwfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        WAVEFORMATEXTENSIBLE* pExt = (WAVEFORMATEXTENSIBLE*)pwfx;
        if (pExt->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) {
            isFloat = true;
        }
    }

    REFERENCE_TIME hnsRequestedDuration = 10000000; // 1 second
    hr = pAudioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, hnsRequestedDuration, 0, pwfx, NULL);
    if (FAILED(hr)) {
        std::cerr << "[Audio] Initialize AudioClient failed: " << hr << std::endl;
        CoTaskMemFree(pwfx);
        pAudioClient->Release();
        pDevice->Release();
        pEnumerator->Release();
        CoUninitialize();
        return;
    }

    hr = pAudioClient->GetService(__uuidof(IAudioCaptureClient), (void**)&pCaptureClient);
    if (FAILED(hr)) {
        std::cerr << "[Audio] GetService CaptureClient failed: " << hr << std::endl;
        CoTaskMemFree(pwfx);
        pAudioClient->Release();
        pDevice->Release();
        pEnumerator->Release();
        CoUninitialize();
        return;
    }

    hr = pAudioClient->Start();
    if (FAILED(hr)) {
        std::cerr << "[Audio] Start AudioClient failed: " << hr << std::endl;
        pCaptureClient->Release();
        CoTaskMemFree(pwfx);
        pAudioClient->Release();
        pDevice->Release();
        pEnumerator->Release();
        CoUninitialize();
        return;
    }

    std::cout << "[Audio] Loopback audio capture running..." << std::endl;

    while (g_running) {
        Sleep(10);

        UINT32 nextPacketSize = 0;
        hr = pCaptureClient->GetNextPacketSize(&nextPacketSize);
        if (FAILED(hr)) {
            std::cerr << "[Audio] GetNextPacketSize failed: " << hr << std::endl;
            break;
        }

        while (nextPacketSize > 0) {
            BYTE* pData = NULL;
            UINT32 numFramesToRead = 0;
            DWORD flags = 0;
            
            hr = pCaptureClient->GetBuffer(&pData, &numFramesToRead, &flags, NULL, NULL);
            if (FAILED(hr)) {
                std::cerr << "[Audio] GetBuffer failed: " << hr << std::endl;
                break;
            }

            if (numFramesToRead > 0) {
                {
                    std::lock_guard<std::mutex> lock(g_audioMutex);
                    if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                        for (UINT32 i = 0; i < numFramesToRead; ++i) {
                            g_inputQueue.push_back(0.0f);
                        }
                    } else {
                        if (isFloat) {
                            float* pFloatData = (float*)pData;
                            for (UINT32 i = 0; i < numFramesToRead; ++i) {
                                float sum = 0.0f;
                                for (int c = 0; c < pwfx->nChannels; ++c) {
                                    sum += pFloatData[i * pwfx->nChannels + c];
                                }
                                g_inputQueue.push_back(sum / pwfx->nChannels);
                            }
                        } else {
                            short* pShortData = (short*)pData;
                            for (UINT32 i = 0; i < numFramesToRead; ++i) {
                                float sum = 0.0f;
                                for (int c = 0; c < pwfx->nChannels; ++c) {
                                    sum += (float)pShortData[i * pwfx->nChannels + c] / 32768.0f;
                                }
                                g_inputQueue.push_back(sum / pwfx->nChannels);
                            }
                        }
                    }
                }
                
                ProcessAudioQueue();
            }

            hr = pCaptureClient->ReleaseBuffer(numFramesToRead);
            if (FAILED(hr)) {
                std::cerr << "[Audio] ReleaseBuffer failed: " << hr << std::endl;
                break;
            }

            hr = pCaptureClient->GetNextPacketSize(&nextPacketSize);
            if (FAILED(hr)) {
                std::cerr << "[Audio] GetNextPacketSize failed: " << hr << std::endl;
                break;
            }
        }
    }

    pAudioClient->Stop();
    pCaptureClient->Release();
    CoTaskMemFree(pwfx);
    pAudioClient->Release();
    pDevice->Release();
    pEnumerator->Release();
    CoUninitialize();
}

// WAV Saving helper
void SaveAudioBuffer(const std::string& filepath) {
    std::vector<short> output;
    {
        std::lock_guard<std::mutex> lock(g_audioMutex);
        output.reserve(g_totalSamples);
        if (g_totalSamples < g_audioBuffer.size()) {
            output.insert(output.end(), g_audioBuffer.begin(), g_audioBuffer.begin() + g_writeIdx);
        } else {
            output.insert(output.end(), g_audioBuffer.begin() + g_writeIdx, g_audioBuffer.end());
            output.insert(output.end(), g_audioBuffer.begin(), g_audioBuffer.begin() + g_writeIdx);
        }
    }

    WavHeader header;
    header.sample_rate = 16000;
    header.byterate = 16000 * 1 * 16 / 8;
    header.block_align = 1 * 16 / 8;
    header.data_size = output.size() * sizeof(short);
    header.overallSize = 36 + header.data_size;

    std::ofstream out(filepath, std::ios::binary);
    if (out.is_open()) {
        out.write(reinterpret_cast<const char*>(&header), sizeof(header));
        out.write(reinterpret_cast<const char*>(output.data()), header.data_size);
        out.close();
        std::cout << "[Audio] Saved last " << (output.size() / 16000) << " seconds to " << filepath << std::endl;
    } else {
        std::cerr << "[Audio] Failed to open file for writing: " << filepath << std::endl;
    }
}

// GDI+ Screenshot helper
int GetEncoderClsid(const WCHAR* format, CLSID* pClsid) {
    UINT num = 0;          
    UINT size = 0;         
    Gdiplus::GetImageEncodersSize(&num, &size);
    if (size == 0) return -1;
    Gdiplus::ImageCodecInfo* pImageCodecInfo = (Gdiplus::ImageCodecInfo*)(malloc(size));
    if (pImageCodecInfo == NULL) return -1;
    Gdiplus::GetImageEncoders(num, size, pImageCodecInfo);
    for (UINT j = 0; j < num; ++j) {
        if (wcscmp(pImageCodecInfo[j].MimeType, format) == 0) {
            *pClsid = pImageCodecInfo[j].Clsid;
            free(pImageCodecInfo);
            return j;  
        }
    }
    free(pImageCodecInfo);
    return -1;
}

bool CaptureScreen(const std::wstring& filename) {
    Gdiplus::GdiplusStartupInput gdiplusStartupInput;
    ULONG_PTR gdiplusToken;
    Gdiplus::Status status = Gdiplus::GdiplusStartup(&gdiplusToken, &gdiplusStartupInput, NULL);
    if (status != Gdiplus::Ok) {
        std::wcerr << L"[Screenshot] GDI+ startup failed" << std::endl;
        return false;
    }

    int x = 0;
    int y = 0;
    int width = GetSystemMetrics(SM_CXSCREEN);
    int height = GetSystemMetrics(SM_CYSCREEN);

    HDC hdcScreen = GetDC(NULL);
    HDC hdcMemDC = CreateCompatibleDC(hdcScreen);
    HBITMAP hbmScreen = CreateCompatibleBitmap(hdcScreen, width, height);
    HGDIOBJ hOld = SelectObject(hdcMemDC, hbmScreen);
    BitBlt(hdcMemDC, 0, 0, width, height, hdcScreen, x, y, SRCCOPY);

    bool success = false;
    {
        Gdiplus::Bitmap image(hbmScreen, NULL);
        CLSID pngClsid;
        if (GetEncoderClsid(L"image/png", &pngClsid) != -1) {
            status = image.Save(filename.c_str(), &pngClsid, NULL);
            if (status == Gdiplus::Ok) {
                success = true;
                std::wcout << L"[Screenshot] Saved screenshot to " << filename << std::endl;
            } else {
                std::wcerr << L"[Screenshot] Save failed, GDI+ error: " << status << std::endl;
            }
        }
    }

    SelectObject(hdcMemDC, hOld);
    DeleteObject(hbmScreen);
    DeleteDC(hdcMemDC);
    ReleaseDC(NULL, hdcScreen);

    Gdiplus::GdiplusShutdown(gdiplusToken);
    return success;
}

// Base64 helper functions
static const std::string base64_chars = 
             "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
             "abcdefghijklmnopqrstuvwxyz"
             "0123456789+/";

std::string Base64Encode(const std::vector<unsigned char>& data) {
    std::string ret;
    int i = 0;
    int j = 0;
    unsigned char char_array_3[3];
    unsigned char char_array_4[4];
    size_t len = data.size();
    size_t idx = 0;

    while (len--) {
        char_array_3[i++] = data[idx++];
        if (i == 3) {
            char_array_4[0] = (char_array_3[0] & 0xfc) >> 2;
            char_array_4[1] = ((char_array_3[0] & 0x03) << 4) + ((char_array_3[1] & 0xf0) >> 4);
            char_array_4[2] = ((char_array_3[1] & 0x0f) << 2) + ((char_array_3[2] & 0xc0) >> 6);
            char_array_4[3] = char_array_3[2] & 0x3f;

            for(i = 0; (i <4) ; i++)
                ret += base64_chars[char_array_4[i]];
            i = 0;
        }
    }

    if (i) {
        for(j = i; j < 3; j++)
            char_array_3[j] = '\0';

        char_array_4[0] = (char_array_3[0] & 0xfc) >> 2;
        char_array_4[1] = ((char_array_3[0] & 0x03) << 4) + ((char_array_3[1] & 0xf0) >> 4);
        char_array_4[2] = ((char_array_3[1] & 0x0f) << 2) + ((char_array_3[2] & 0xc0) >> 6);

        for (j = 0; (j < i + 1); j++)
            ret += base64_chars[char_array_4[j]];

        while((i++ < 3))
            ret += '=';
    }

    return ret;
}

std::vector<unsigned char> ReadBinaryFile(const std::string& filepath) {
    std::ifstream file(filepath, std::ios::binary);
    if (!file.is_open()) return {};
    file.seekg(0, std::ios::end);
    size_t size = file.tellg();
    file.seekg(0, std::ios::beg);
    std::vector<unsigned char> data(size);
    file.read(reinterpret_cast<char*>(data.data()), size);
    return data;
}

std::string EscapeJsonString(const std::string& input) {
    std::string output;
    for (char c : input) {
        if (c == '"') output += "\\\"";
        else if (c == '\\') output += "\\\\";
        else if (c == '\n') output += "\\n";
        else if (c == '\r') output += "\\r";
        else if (c == '\t') output += "\\t";
        else if ((unsigned char)c < 32) {
            char buf[8];
            sprintf(buf, "\\u%04x", c);
            output += buf;
        } else {
            output += c;
        }
    }
    return output;
}

std::wstring Utf8ToWide(const std::string& str) {
    if (str.empty()) return L"";
    int size_needed = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), (int)str.length(), NULL, 0);
    std::wstring wstrTo(size_needed, 0);
    MultiByteToWideChar(CP_UTF8, 0, str.c_str(), (int)str.length(), &wstrTo[0], size_needed);
    return wstrTo;
}

std::string ExtractTextFromGeminiChunk(const std::string& chunkJson) {
    try {
        auto parsed = crow::json::load(chunkJson);
        if (!parsed) return "";
        
        if (parsed.has("error")) {
            auto err = parsed["error"];
            if (err.has("message")) {
                return "Error from Gemini API: " + std::string(err["message"].s());
            }
        }
        
        if (parsed.has("candidates")) {
            auto candidates = parsed["candidates"];
            if (candidates.t() == crow::json::type::List && candidates.size() > 0) {
                auto candidate = candidates[0];
                if (candidate.has("content")) {
                    auto content = candidate["content"];
                    if (content.has("parts")) {
                        auto parts = content["parts"];
                        if (parts.t() == crow::json::type::List && parts.size() > 0) {
                            auto part = parts[0];
                            if (part.has("text")) {
                                return part["text"].s();
                            }
                        }
                    }
                }
            }
        }
    } catch (...) {
        // Ignore JSON parsing errors
    }
    return "";
}

std::string BuildGeminiPayloadFromCrowJson(const std::string& prompt, const crow::json::rvalue& history) {
    std::string payload = "{\n";
    
    // 1. System instruction
    payload += "  \"systemInstruction\": {\n";
    payload += "    \"parts\": [\n";
    payload += "      { \"text\": \"" + EscapeJsonString(SYSTEM_INSTRUCTION) + "\" }\n";
    payload += "    ]\n";
    payload += "  },\n";
    
    // 2. Contents
    payload += "  \"contents\": [\n";
    
    bool hasHistory = false;
    if (history.t() == crow::json::type::List && history.size() > 0) {
        hasHistory = true;
        for (size_t i = 0; i < history.size(); ++i) {
            auto& msg = history[i];
            std::string role = "user";
            if (msg.has("role")) {
                role = msg["role"].s();
            }
            std::string content = "";
            if (msg.has("content")) {
                content = msg["content"].s();
            }
            
            payload += "    {\n";
            payload += "      \"role\": \"" + role + "\",\n";
            payload += "      \"parts\": [ { \"text\": \"" + EscapeJsonString(content) + "\" } ]\n";
            payload += "    },\n";
        }
    }
    
    // Current user prompt
    payload += "    {\n";
    payload += "      \"role\": \"user\",\n";
    payload += "      \"parts\": [\n";
    
    // Inject screenshot and audio if history is empty
    if (!hasHistory) {
        std::vector<unsigned char> screenshotBytes = ReadBinaryFile("screenshot.png");
        if (!screenshotBytes.empty()) {
            std::string b64 = Base64Encode(screenshotBytes);
            payload += "        {\n";
            payload += "          \"inlineData\": {\n";
            payload += "            \"mimeType\": \"image/png\",\n";
            payload += "            \"data\": \"" + b64 + "\"\n";
            payload += "          }\n";
            payload += "        },\n";
        }
        
        std::vector<unsigned char> audioBytes = ReadBinaryFile("audio.wav");
        if (!audioBytes.empty()) {
            std::string b64 = Base64Encode(audioBytes);
            payload += "        {\n";
            payload += "          \"inlineData\": {\n";
            payload += "            \"mimeType\": \"audio/wav\",\n";
            payload += "            \"data\": \"" + b64 + "\"\n";
            payload += "          }\n";
            payload += "        },\n";
        }
    }
    
    payload += "        { \"text\": \"" + EscapeJsonString(prompt) + "\" }\n";
    payload += "      ]\n";
    payload += "    }\n";
    
    payload += "  ]\n";
    payload += "}";
    
    return payload;
}

bool CallGeminiStreaming(const std::wstring& apiKey, const std::string& payload, crow::response& res) {
    std::wstring host = L"generativelanguage.googleapis.com";
    std::wstring path = L"/v1beta/models/gemini-2.5-flash:streamGenerateContent?alt=sse&key=" + apiKey;

    HINTERNET hSession = WinHttpOpen(L"DoubtHelper/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;

    WinHttpSetTimeouts(hSession, 10000, 10000, 30000, 60000);

    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return false;
    }

    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", path.c_str(), NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    std::wstring headers = L"Content-Type: application/json\r\n";
    BOOL bResults = WinHttpSendRequest(hRequest, headers.c_str(), (DWORD)-1, (LPVOID)payload.c_str(), (DWORD)payload.length(), (DWORD)payload.length(), 0);

    if (bResults) {
        bResults = WinHttpReceiveResponse(hRequest, NULL);
    }

    if (!bResults) {
        DWORD err = GetLastError();
        char errBuf[128];
        sprintf(errBuf, "data: {\"error\": \"WinHTTP request failed with error code %lu\"}\n\n", err);
        res.write(errBuf);
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    std::string responseBuffer;
    char buffer[4096];
    DWORD dwSize = 0;
    DWORD dwDownloaded = 0;

    do {
        dwSize = 0;
        if (!WinHttpQueryDataAvailable(hRequest, &dwSize)) {
            break;
        }
        if (dwSize == 0) break;

        DWORD toRead = std::min(dwSize, (DWORD)sizeof(buffer));
        if (WinHttpReadData(hRequest, buffer, toRead, &dwDownloaded)) {
            if (dwDownloaded > 0) {
                responseBuffer.append(buffer, dwDownloaded);
                
                size_t newlinePos;
                while ((newlinePos = responseBuffer.find('\n')) != std::string::npos) {
                    std::string line = responseBuffer.substr(0, newlinePos);
                    responseBuffer.erase(0, newlinePos + 1);

                    if (!line.empty() && line.back() == '\r') {
                        line.pop_back();
                    }

                    if (line.rfind("data: ", 0) == 0) {
                        std::string jsonStr = line.substr(6);
                        std::string text = ExtractTextFromGeminiChunk(jsonStr);
                        if (!text.empty()) {
                            std::string sseChunk = "data: {\"text\": \"" + EscapeJsonString(text) + "\"}\n\n";
                            res.write(sseChunk);
                        }
                    }
                }
            }
        } else {
            break;
        }

        if (!res.is_alive()) {
            break;
        }
    } while (dwSize > 0);

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return true;
}

void BroadcastNewDoubt() {
    std::lock_guard<std::mutex> lock(g_sseMutex);
    std::cout << "[SSE] Broadcasting 'new_doubt' to " << g_sseClients.size() << " clients..." << std::endl;
    for (auto res : g_sseClients) {
        if (res->is_alive()) {
            res->write("data: new_doubt\n\n");
        }
    }
}

void OnHotkeyTriggered(int port) {
    std::cout << "\n========================================" << std::endl;
    std::cout << "[Trigger] Hotkey pressed! Capturing doubt..." << std::endl;
    
    // Audio visual indicator beep
    Beep(523, 100); // C5 note
    Beep(659, 100); // E5 note

    // Capture screenshot
    CaptureScreen(L"screenshot.png");

    // Capture last 60 seconds audio
    SaveAudioBuffer("audio.wav");

    // Check if we have active clients
    bool hasClients = false;
    {
        std::lock_guard<std::mutex> lock(g_sseMutex);
        hasClients = !g_sseClients.empty();
    }

    if (hasClients) {
        std::cout << "[Server] Notifying active dashboard clients..." << std::endl;
        BroadcastNewDoubt();
    } else {
        std::cout << "[Server] Dashboard not open. Launching browser..." << std::endl;
        std::string url = "http://127.0.0.1:" + std::to_string(port) + "/";
        std::string cmd = "start " + url;
        system(cmd.c_str());
    }
    std::cout << "========================================" << std::endl;
}

BOOL WINAPI ConsoleHandler(DWORD signal) {
    if (signal == CTRL_C_EVENT || signal == CTRL_CLOSE_EVENT) {
        std::cout << "\n[System] Exiting gracefully..." << std::endl;
        g_running = false;
        if (g_app) {
            g_app->stop();
        }
        return TRUE;
    }
    return FALSE;
}

int main() {
    std::cout << "========================================" << std::endl;
    std::cout << "        Doubt Clearing Assistant        " << std::endl;
    std::cout << "========================================" << std::endl;

    // Load config
    std::map<std::string, std::string> env = ReadEnvFile(".env");
    int port = 5000;
    if (env.count("PORT")) {
        port = std::stoi(env["PORT"]);
    }

    if (env.count("GEMINI_API_KEY")) {
        g_apiKey = env["GEMINI_API_KEY"];
    }

    std::string modStr = "MOD_CONTROL|MOD_SHIFT";
    if (env.count("HOTKEY_MODIFIERS")) {
        modStr = env["HOTKEY_MODIFIERS"];
    }

    std::string keyStr = "H";
    if (env.count("HOTKEY_KEY")) {
        keyStr = env["HOTKEY_KEY"];
    }

    UINT modifiers = ParseModifiers(modStr);
    UINT key = ParseKey(keyStr);

    std::cout << "[Config] Loading hotkey configuration..." << std::endl;
    std::cout << "[Config] Modifiers: " << modStr << std::endl;
    std::cout << "[Config] Key: " << keyStr << std::endl;
    std::cout << "[Config] Local Server Port: " << port << std::endl;

    // Start WASAPI audio capture in background
    std::thread captureThread(AudioCaptureThread);

    // Set console ctrl handler for clean exit
    SetConsoleCtrlHandler(ConsoleHandler, TRUE);

    // Setup Crow server
    crow::SimpleApp app;
    g_app = &app;

    // Routes
    CROW_ROUTE(app, "/")
    ([](crow::response& res) {
        std::ifstream file("templates/index.html", std::ios::binary);
        if (!file.is_open()) {
            res.code = 404;
            res.write("index.html not found. Please compile frontend assets.");
            res.end();
            return;
        }
        std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        res.set_header("Content-Type", "text/html; charset=utf-8");
        res.write(content);
        res.end();
    });

    CROW_ROUTE(app, "/screenshot.png")
    ([](crow::response& res) {
        std::ifstream file("screenshot.png", std::ios::binary);
        if (!file.is_open()) {
            res.code = 404;
            res.write("Screenshot not found");
            res.end();
            return;
        }
        std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        res.set_header("Content-Type", "image/png");
        res.write(content);
        res.end();
    });

    CROW_ROUTE(app, "/audio.wav")
    ([](crow::response& res) {
        std::ifstream file("audio.wav", std::ios::binary);
        if (!file.is_open()) {
            res.code = 404;
            res.write("Audio file not found");
            res.end();
            return;
        }
        std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        res.set_header("Content-Type", "audio/wav");
        res.write(content);
        res.end();
    });

    CROW_ROUTE(app, "/api/context")
    ([](crow::response& res) {
        bool has_ss = false;
        {
            std::ifstream f("screenshot.png");
            has_ss = f.good();
        }
        bool has_audio = false;
        size_t audio_size = 0;
        {
            std::ifstream f("audio.wav", std::ios::binary | std::ios::ate);
            if (f.good()) {
                has_audio = true;
                audio_size = f.tellg();
            }
        }
        double audio_duration = has_audio ? (double)audio_size / 32000.0 : 0.0;

        crow::json::wvalue root;
        root["has_screenshot"] = has_ss;
        root["has_audio"] = has_audio;
        root["audio_duration_seconds"] = std::round(audio_duration * 10.0) / 10.0;

        res.set_header("Content-Type", "application/json");
        res.write(root.dump());
        res.end();
    });

    CROW_ROUTE(app, "/events")
    ([](crow::response& res) {
        res.set_header("Content-Type", "text/event-stream");
        res.set_header("Cache-Control", "no-cache");
        res.set_header("Connection", "keep-alive");
        res.set_header("Access-Control-Allow-Origin", "*");

        res.write("data: ping\n\n");

        {
            std::lock_guard<std::mutex> lock(g_sseMutex);
            g_sseClients.push_back(&res);
        }

        while (res.is_alive()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }

        {
            std::lock_guard<std::mutex> lock(g_sseMutex);
            auto it = std::find(g_sseClients.begin(), g_sseClients.end(), &res);
            if (it != g_sseClients.end()) {
                g_sseClients.erase(it);
            }
        }
        
        res.end();
    });

    CROW_ROUTE(app, "/api/explain").methods("POST"_method)
    ([](const crow::request& req, crow::response& res) {
        res.set_header("Content-Type", "text/event-stream");
        res.set_header("Cache-Control", "no-cache");
        res.set_header("Connection", "keep-alive");
        res.set_header("Access-Control-Allow-Origin", "*");

        auto parsed = crow::json::load(req.body);
        if (!parsed) {
            res.write("data: {\"error\": \"Invalid JSON request body\"}\n\n");
            res.end();
            return;
        }

        std::string prompt = "Explain what is on my screen and what is discussed in the audio. Help me clear my doubt.";
        if (parsed.has("prompt")) {
            prompt = parsed["prompt"].s();
        }

        crow::json::rvalue history;
        if (parsed.has("history")) {
            history = parsed["history"];
        }

        std::string payload = BuildGeminiPayloadFromCrowJson(prompt, history);
        std::wstring apiKeyWide = Utf8ToWide(g_apiKey);

        if (g_apiKey.empty()) {
            res.write("data: {\"error\": \"GEMINI_API_KEY is not configured in .env file\"}\n\n");
            res.end();
            return;
        }

        CallGeminiStreaming(apiKeyWide, payload, res);
        res.end();
    });

    // Force creation of a message queue for the main thread before registering hotkey
    MSG tempMsg;
    PeekMessage(&tempMsg, NULL, 0, 0, PM_NOREMOVE);

    // Register hotkey on the main thread first
    int hotkeyId = 1;
    if (!RegisterHotKey(NULL, hotkeyId, modifiers, key)) {
        std::cerr << "[Error] Global hotkey registration failed! Error code: " << GetLastError() << std::endl;
        std::cerr << "Try configuring a different hotkey combination in your .env file." << std::endl;
        g_running = false;
        if (captureThread.joinable()) {
            captureThread.join();
        }
        return 1;
    }

    // Start Crow in a separate thread
    std::thread serverThread([&]() {
        app.port(port).multithreaded().run();
    });
    
    std::cout << "[Hotkey] Registered successfully. Press hotkey to capture doubt context." << std::endl;
    std::cout << "Press Ctrl + C in this terminal to exit." << std::endl;

    // Message loop
    MSG msg = {0};
    while (GetMessage(&msg, NULL, 0, 0) != 0) {
        if (msg.message == WM_HOTKEY && msg.wParam == hotkeyId) {
            OnHotkeyTriggered(port);
        }
    }

    UnregisterHotKey(NULL, hotkeyId);
    g_running = false;
    app.stop();
    
    if (serverThread.joinable()) {
        serverThread.join();
    }
    if (captureThread.joinable()) {
        captureThread.join();
    }
    return 0;
}
