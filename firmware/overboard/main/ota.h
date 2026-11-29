#pragma once
#include <stdbool.h>
#include "cJSON.h"

// Firmware-Update ueber die USB-Verbindung zum PC-Programm (A/B-Update mit Rueckfall).
//
// PC -> Geraet:  {"t":"ota_begin","size":N,"sha":"<64 Hex>"}   Update beginnen (das Programm kommt in den freien Platz)
//                {"t":"ota_data","off":O,"d":"<Base64>"}        ein Stueck (O = Versatz, muss lueckenlos folgen)
//                {"t":"ota_end"}                                 fertig: pruefen, umstellen, neu starten
//                {"t":"ota_abort"}                               abbrechen
// Geraet -> PC:  {"t":"ota_ack","off":O}                        Stueck angenommen (O = bisher erhaltene Bytes)
//                {"t":"ota_result","ok":true|false,"error":"..."}

// Sender fuer Zeilen an den PC (von pclink gesetzt).
void ota_set_sender(void (*send_line)(const char *line));

// Nachricht "ota_*" bearbeiten. true, wenn der Typ zu OTA gehoert.
bool ota_handle(const char *type, const cJSON *root);

// Beim Start: wartet die laufende Firmware nach einem Update auf Bestaetigung? Dann laeuft ein Zeitgeber, nach dem das Geraet zur
// vorigen Firmware zurueckkehrt.
void ota_boot_check(void);

// Das PC-Programm hat sich gemeldet (hello): die neue Firmware ist gut, der Rueckfall wird abgebrochen.
void ota_confirm(void);

// Bezeichnung des laufenden Programmplatzes ("ota_0" oder "ota_1") fuer das hello.
const char *ota_running_slot(void);
