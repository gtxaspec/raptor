/*
 * ric_json.h -- GPIO pin discovery from a thingino device file
 */
#ifndef RIC_JSON_H
#define RIC_JSON_H

#include "ric.h"

/*
 * Fill any still-unset (-1) IR-cut / IR LED pins and non-explicit
 * actuator timing in c from the JSON device description at path. An
 * IR LED bank with neither a pin nor a PWM channel may come back with
 * either one, and a PWM bank with its non-explicit level. A missing
 * file is silent; a file that exists but cannot be used warns.
 */
void ric_json_gpio_load(ric_config_t *c, const char *path);

/*
 * "ircut": 999 names no pin: the filter hangs off a motor driver's
 * character device. These are the nodes tried, in order, NULL-ended;
 * the first that exists becomes c->ircut_dev. Tests point it elsewhere.
 */
extern const char *const *ric_ircut_dev_paths;

/* Look for the node now; true and c->ircut_dev set when one exists */
bool ric_ircut_dev_probe(ric_config_t *c);

#endif /* RIC_JSON_H */
