#pragma once

#include "language.h"
#include "../../out/i18n/catalog.h"

static inline int xj380_catalog_compare(const char *left, const char *right)
{
    while (*left && (unsigned char)*left == (unsigned char)*right) { ++left; ++right; }
    return (unsigned char)*left - (unsigned char)*right;
}

// Shared by native product UI and XAPI. Catalog storage has image lifetime;
// lookups neither allocate nor access the filesystem.
static inline const char *xj380_translate(int language, const char *key, const char *fallback)
{
    if (!key) return fallback ? fallback : "";
    language = xj380_language_normalize(language);
    unsigned low = 0, high = sizeof(xj380_catalog) / sizeof(xj380_catalog[0]);
    const struct Xj380CatalogEntry *entry = 0;
    while (low < high)
    {
        unsigned middle = low + (high - low) / 2;
        int comparison = xj380_catalog_compare(key, xj380_catalog[middle].key);
        if (!comparison) { entry = &xj380_catalog[middle]; break; }
        if (comparison < 0) high = middle;
        else low = middle + 1;
    }
    if (!entry)
    {
        low = 0;
        high = sizeof(xj380_catalog_aliases) / sizeof(xj380_catalog_aliases[0]) - 1;
        while (low < high)
        {
            unsigned middle = low + (high - low) / 2;
            int comparison = xj380_catalog_compare(key, xj380_catalog_aliases[middle].source);
            if (!comparison) { entry = &xj380_catalog[xj380_catalog_aliases[middle].index]; break; }
            if (comparison < 0) high = middle;
            else low = middle + 1;
        }
    }
    if (entry && entry->text[language]) return entry->text[language];
    if (fallback) return fallback;
    if (entry && entry->text[0]) return entry->text[0];
    if (entry && entry->text[1]) return entry->text[1];
    return key;
}
