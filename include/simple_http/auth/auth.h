#pragma once

// Authentication primitives domain aggregate: JWT/JWKS, OAuth2 and OIDC.
//
// This is the convenience entry for application code. Server-only callers that
// only verify local JWTs should include auth/jwt.h directly so they do not pull
// in the OAuth2/OIDC client transport (client/client.h).

#include "simple_http/auth/jwks.h"
#include "simple_http/auth/jwks_fetch.h"
#include "simple_http/auth/jwt.h"
#include "simple_http/auth/oauth2.h"
#include "simple_http/auth/oidc.h"
