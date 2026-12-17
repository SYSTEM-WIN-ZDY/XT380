#pragma once

#include <x3api.h>
#include <xapi_json.h>
#include <fcntl.h>
#include <unistd.h>
#include <user/settings.h>
#include <xi18n.h>

static inline int xj380_normalize_language(int language)
{
    return xj380_language_normalize(language);
}

static inline int xj380_read_language()
{
    int language = XJ380_LANGUAGE_ZH_CN;

    UserInfo user;
    memset(&user, 0, sizeof(user));
    xapi_GetCurrentUser(&user);
    if (user.name[0] == '\0') return language;

    char path[256];
    memset(path, 0, sizeof(path));
    snprintf(path, sizeof(path), "/users/%s/settings.json", user.name);

    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return language;

    char *json_text = (char *)malloc(65536);
    size_t json_length = 0;
    if (json_text != NULL)
    {
        while (json_length < 65535)
        {
            ssize_t got = read(fd, json_text + json_length, 65535 - json_length);
            if (got <= 0) break;
            json_length += (size_t)got;
        }
        json_text[json_length] = '\0';
        if (json_length > 0)
        {
            XJsonDocument document;
            memset(&document, 0, sizeof(document));
            if (xapi_parseJson(json_text, &document) == XAPI_JSON_PARSE_OK && document.root != NULL &&
                document.root->type == XAPI_JSON_VALUE_OBJECT)
            {
                XJsonValue *value = xapi_jsonObjectGet(document.root, "language");
                if (value != NULL && value->type == XAPI_JSON_VALUE_NUMBER)
                    language = xj380_language_from_number(&value->as.numberValue);
            }
            xapi_freeJsonDocument(&document);
        }
        free(json_text);
    }
    close(fd);
    return xj380_normalize_language(language);
}

static inline UINT64 xj380_read_setting_number(const char *name, UINT64 fallback)
{
    if (name == NULL || name[0] == '\0') return fallback;

    UserInfo user;
    memset(&user, 0, sizeof(user));
    xapi_GetCurrentUser(&user);
    if (user.name[0] == '\0') return fallback;

    char path[256];
    memset(path, 0, sizeof(path));
    snprintf(path, sizeof(path), "/users/%s/settings.json", user.name);

    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return fallback;

    UINT64 result = fallback;
    char *json_text = (char *)malloc(65536);
    size_t json_length = 0;
    if (json_text != NULL)
    {
        while (json_length < 65535)
        {
            ssize_t got = read(fd, json_text + json_length, 65535 - json_length);
            if (got <= 0) break;
            json_length += (size_t)got;
        }
        json_text[json_length] = '\0';
        if (json_length > 0)
        {
            XJsonDocument document;
            memset(&document, 0, sizeof(document));
            if (xapi_parseJson(json_text, &document) == XAPI_JSON_PARSE_OK && document.root != NULL &&
                document.root->type == XAPI_JSON_VALUE_OBJECT)
            {
                XJsonValue *value = xapi_jsonObjectGet(document.root, name);
                if (value != NULL && value->type == XAPI_JSON_VALUE_NUMBER && value->as.numberValue >= 0)
                    result = (UINT64)value->as.numberValue;
            }
            xapi_freeJsonDocument(&document);
        }
        free(json_text);
    }
    close(fd);
    return result;
}

static inline char *xj380_tr_lang(int language, const char *zh_cn, const char *en_us)
{
    language = xj380_normalize_language(language);
    return (char *)xapi_Translate(language, en_us, language == XJ380_LANGUAGE_EN_US ? en_us : zh_cn);
}

static inline const char *xj380_tr_key_lang(int language, const char *key, const char *fallback = NULL)
{
    return xapi_Translate(xj380_normalize_language(language), key, fallback);
}

static inline char *xj380_tr(const char *zh_cn, const char *en_us)
{
    return xj380_tr_lang(xj380_read_language(), zh_cn, en_us);
}
