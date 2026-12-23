/* SPDX-License-Identifier: Apache-2.0 */
#include "cn_tables.h"

bool cn_id_is_functional(uint32_t id, bool ext)
{
    return ext ? (id == CN_FUNCTIONAL_ID_29) : (id == CN_FUNCTIONAL_ID_11);
}

bool cn_tables_valid(const cn_tables_t *t)
{
    if (t == NULL || t->ecus == NULL || t->dids == NULL) {
        return false;
    }
    if (t->n_ecus == 0u || t->n_ecus > CN_MAX_ECUS || t->n_dids == 0u || t->n_dids > CN_MAX_DIDS) {
        return false;
    }
    for (uint8_t i = 0; i < t->n_ecus; i++) {
        const cn_ecu_t *e = &t->ecus[i];
        if (cn_id_is_functional(e->req_id, e->ext) || cn_id_is_functional(e->resp_id, e->ext)) {
            return false;
        }
        if (e->req_id == e->resp_id) {
            return false;
        }
        if (!e->ext && (e->req_id > 0x7FFu || e->resp_id > 0x7FFu)) {
            return false;
        }
        if (e->ext && (e->req_id > 0x1FFFFFFFu || e->resp_id > 0x1FFFFFFFu)) {
            return false;
        }
        for (uint8_t j = 0; j < i; j++) {
            if (t->ecus[j].ext == e->ext &&
                (t->ecus[j].req_id == e->req_id || t->ecus[j].resp_id == e->resp_id ||
                 t->ecus[j].req_id == e->resp_id || t->ecus[j].resp_id == e->req_id)) {
                return false;
            }
        }
    }
    for (uint8_t i = 0; i < t->n_dids; i++) {
        if (t->dids[i].ecu >= t->n_ecus) {
            return false;
        }
        for (uint8_t j = 0; j < i; j++) {
            if (t->dids[j].did == t->dids[i].did) {
                return false;
            }
        }
    }
    if (t->range.count != 0u) {
        /* the DID range (2026-12-08): at most 128 DIDs, DID 0 and 0xFFFF are never in it, no wrap past 0xFFFE, a real ECU, and no exact
         * row inside it (one DID is never covered twice, so the ECU of a DID stays unambiguous) */
        uint32_t first = t->range.did_first;
        uint32_t last = first + (uint32_t)t->range.count - 1u;
        if (t->range.count > CN_RANGE_MAX_COUNT || first == 0u || last > 0xFFFEu || t->range.ecu >= t->n_ecus) {
            return false;
        }
        for (uint8_t i = 0; i < t->n_dids; i++) {
            if (t->dids[i].did >= first && t->dids[i].did <= last) {
                return false;
            }
        }
    }
    return true;
}

bool cn_tables_in_range(const cn_tables_t *t, uint8_t ecu_idx, uint16_t did)
{
    if (t == NULL || t->range.count == 0u || t->range.count > CN_RANGE_MAX_COUNT) {
        return false;
    }
    return ecu_idx == t->range.ecu && did >= t->range.did_first && (uint32_t)did - (uint32_t)t->range.did_first < (uint32_t)t->range.count;
}

int cn_tables_find_ecu_by_req(const cn_tables_t *t, uint32_t id, bool ext)
{
    if (t == NULL) {
        return -1;
    }
    for (uint8_t i = 0; i < t->n_ecus; i++) {
        if (t->ecus[i].req_id == id && t->ecus[i].ext == ext) {
            return (int)i;
        }
    }
    return -1;
}

int cn_tables_find_did(const cn_tables_t *t, uint16_t did)
{
    if (t == NULL) {
        return -1;
    }
    for (uint8_t i = 0; i < t->n_dids; i++) {
        if (t->dids[i].did == did) {
            return (int)i;
        }
    }
    return -1;
}

bool cn_tables_is_own_id(const cn_tables_t *t, uint32_t id, bool ext)
{
    if (t == NULL) {
        return false;
    }
    for (uint8_t i = 0; i < t->n_ecus; i++) {
        if (t->ecus[i].ext == ext && (t->ecus[i].req_id == id || t->ecus[i].resp_id == id)) {
            return true;
        }
    }
    return false;
}

bool cn_tables_ecu_allows_ext_session(const cn_tables_t *t, uint8_t ecu)
{
    if (t == NULL) {
        return false;
    }
    for (uint8_t i = 0; i < t->n_dids; i++) {
        if (t->dids[i].ecu == ecu && t->dids[i].needs_ext_session) {
            return true;
        }
    }
    return false;
}
