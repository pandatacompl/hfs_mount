#pragma once

// First start: the user must accept that the program is experimental and used at their own
// risk. Asked again on every new program version. Returns true when already accepted for this
// version (stored per Windows user) or accepted now.
bool ensureAgreementAccepted();
