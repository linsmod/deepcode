        // Build the request body exactly like the curl path, then hand the
        // transport to the embedder. The callback returns a parsed
        // adam_llm_response_t (typically via adam_json_parse_response()).
        const char *body = adam_json_build_request(
            arena, s->api_format, s->model,
            msgs, msg_count, s->tools, s->tool_count,
            s->temperature, s->max_tokens, s->top_p,
            s->response_format
        );
        if (!body) {
            return (adam_llm_response_t){
                .error = ADAM_ERR_JSON,
                .error_msg = arena_strdup(arena, "failed to build request JSON"),
            };
        }

        // URL: same precedence as the curl path
        const char *url = s->base_url;
        char *gemini_url = NULL;
        if (!url) {
            if (s->api_format == ADAM_API_GEMINI) {
                const char *model = s->model ? s->model : "gemini-2.0-flash";
                size_t gurl_len = strlen(model) + (s->api_key ? strlen(s->api_key) : 0) + 128;
                gemini_url = arena_alloc(arena, gurl_len);
                if (gemini_url)
                    snprintf(gemini_url, gurl_len,
                        "https://generativelanguage.googleapis.com/v1beta/models/%s:generateContent?key=%s",
                        model, s->api_key ? s->api_key : "");
                url = gemini_url;
            } else if (s->api_format == ADAM_API_ANTHROPIC) {
                url = "https://api.anthropic.com/v1/messages";
            } else {
                url = "https://api.openai.com/v1/chat/completions";
            }
        }

        // headers_json: [["key","val"],...] for the embedder's transport
        {
            const char *auth_val = "";
            if (s->api_format == ADAM_API_ANTHROPIC)
                auth_val = s->api_key;           // x-api-key: value only
            else if (s->api_format == ADAM_API_OPENAI)
                auth_val = s->api_key;
            const char *auth_hdr_name =
                (s->api_format == ADAM_API_ANTHROPIC) ? "x-api-key" : "Authorization";
            size_t hj_len = strlen(auth_hdr_name) + strlen(auth_val) + 96;
            char *headers_json = arena_alloc(arena, hj_len);
            if (!headers_json) {
                return (adam_llm_response_t){
                    .error = ADAM_ERR_ALLOC,
                };
            }
            if (s->api_format == ADAM_API_GEMINI)
                snprintf(headers_json, hj_len,
                         "[[\"Content-Type\",\"application/json\"]]");
            else if (s->api_format == ADAM_API_ANTHROPIC)
                snprintf(headers_json, hj_len,
                         "[[\"Content-Type\",\"application/json\"],[\"%s\",\"%s\"]]",
                         auth_hdr_name, auth_val);
            else
                snprintf(headers_json, hj_len,
                         "[[\"Content-Type\",\"application/json\"],[\"%s\",\"Bearer %s\"]]",
                         auth_hdr_name, auth_val);
            return s->http_fn(s->http_ctx, url, "POST", headers_json,
                              body, strlen(body), arena);
        }
