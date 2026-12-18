// prov.h - provider dylib registry.
// Translators (claude, gemini, acp, oauth, chatgpt, openai) live in
// libs/libctok_prov_*.dylib and are dlopen'd at runtime. A missing dylib
// never crashes anything: calls fail with "no translater found can't be
// used" and ctok_prov_available() reports the type as unusable.
#ifndef PROV_H
#define PROV_H

// nonzero when the translator dylib serving this account type is loaded.
// type may be NULL/""/"claude" for legacy claude accounts.
int ctok_prov_available(const char *type);

#endif
