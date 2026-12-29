#pragma once
#include "tjs.h"
#include "StorageIntf.h"
#include <string>

class ApplicationSpecialPath {
public:
    static inline std::string sEmbedSaveDir;

    static void SetEmbedSaveDirectory(const std::string &dir) {
        sEmbedSaveDir = dir;
        if(!sEmbedSaveDir.empty() && sEmbedSaveDir.back() != '/' &&
           sEmbedSaveDir.back() != '\\') {
            sEmbedSaveDir.push_back('/');
        }
    }

    static ttstr ReplaceStringAll(ttstr src, const ttstr &target,
                                  const ttstr &dest) {
        src.Replace(target, dest);
        return src;
    }

    static ttstr GetDataPathDirectory(const ttstr &datapath,
                                      const ttstr &exename) {
        (void)exename;
        if(!sEmbedSaveDir.empty()) {
            return ttstr(sEmbedSaveDir);
        }
        if(!datapath.IsEmpty()) {
            ttstr overridePath = datapath;
            TVPGetLocalName(overridePath);
            if(!overridePath.IsEmpty() &&
               overridePath.GetLastChar() != TJS_W('/') &&
               overridePath.GetLastChar() != TJS_W('\\')) {
                overridePath += TJS_W('/');
            }
            return overridePath;
        }
        ttstr nativeDataPath = TVPGetAppPath();
        TVPGetLocalName(nativeDataPath);
        nativeDataPath += "/savedata/";
        return nativeDataPath;
    }
};