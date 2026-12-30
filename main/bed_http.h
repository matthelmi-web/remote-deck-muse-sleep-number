static void bed_call(const net_job_t *job, bool auto_pc)
{
    bed_result_t r = { .code = "bridge", .epoch = job->bed_epoch, .auto_pc = auto_pc };
    char resp[384] = {0}, body[96];
    bool write = job->target == 0 || job->target == 1;
    if (!bed_visible || job->bed_epoch != bed_epoch) {
        strcpy(r.code, "cancelled");
        xQueueOverwrite(bed_results, &r);
        return;
    }
    if (!s_ca_der_len || !s_bearer_token[0]) {
        strcpy(r.code, "creds");
        xQueueOverwrite(bed_results, &r);
        return;
    }
    if (!s_wifi_connected || (write && esp_timer_get_time() - job->bed_queued_at > 15000000LL)) {
        xQueueOverwrite(bed_results, &r);
        return;
    }
    if (!s_bridge_online || !s_bridge_host[0]) (void)udp_discover_bridge();
    if (write) {
        snprintf(body, sizeof(body), "{\"side\":\"%s\",\"value\":%d,\"revision\":\"%.16s\"}",
                 job->target ? "right" : "left", job->bed_level, job->action);
        strcpy(r.code, "uncertain");
    }
    int code = bridge_http_call("/api/bed", write ? HTTP_METHOD_POST : HTTP_METHOD_GET,
                                write ? "application/json" : NULL, write ? body : NULL,
                                write ? strlen(body) : 0, resp, sizeof(resp), 22000);
    if (!write && code < 0 && bed_visible && job->bed_epoch == bed_epoch && udp_discover_bridge()) {
        code = bridge_http_call("/api/bed", HTTP_METHOD_GET, NULL, NULL, 0, resp, sizeof(resp), 22000);
    }
    if (code == 200) s_bridge_online = true;
    else if (code == 401 || code == 403) strcpy(r.code, "auth");
    cJSON *root = code == 200 ? cJSON_Parse(resp) : NULL;
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "ok"))) {
        const char *rev = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "revision"));
        if (write && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "sent"))) {
            strcpy(r.code, "sent");
        } else if (rev && strlen(rev) == 16 && strspn(rev, "0123456789abcdef") == 16) {
            cJSON *l = cJSON_GetObjectItemCaseSensitive(root, "left");
            cJSON *h = cJSON_GetObjectItemCaseSensitive(root, "right");
            if (cJSON_IsNumber(l) && cJSON_IsNumber(h) && l->valueint >= 5 && l->valueint <= 100 &&
                h->valueint >= 5 && h->valueint <= 100 && !(l->valueint % 5) && !(h->valueint % 5)) {
                r.values[0] = l->valueint;
                r.values[1] = h->valueint;
                memcpy(r.revision, rev, 17);
                strcpy(r.code, "ok");
            }
        }
    } else if (root) {
        const char *why = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "error"));
        if (why && strlen(why) < sizeof(r.code) && strspn(why, "abcdefghijklmnopqrstuvwxyz") == strlen(why) &&
            strcmp(why, "ok") && strcmp(why, "sent")) {
            strcpy(r.code, why);
        }
    }
    cJSON_Delete(root);
    xQueueOverwrite(bed_results, &r);
}
