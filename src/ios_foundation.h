/* Host Foundation helpers shared with the other iOS host modules. */
#ifndef IOS_FOUNDATION_H
#define IOS_FOUNDATION_H
#include <stdint.h>

void ios_foundation_init(void);
char *ns_utf8(uint32_t string);            /* malloc'd UTF-8 copy */
uint32_t ns_string(const char *utf8);      /* autoreleased NSString */
uint32_t ns_array(void);                   /* autoreleased NSMutableArray */
void ns_array_add(uint32_t array, uint32_t object);
uint32_t ns_array_count(uint32_t array);
uint32_t ns_array_at(uint32_t array, uint32_t index);
uint32_t ns_dict(void);                    /* autoreleased NSMutableDictionary */
void ns_dict_set(uint32_t dict, uint32_t key, uint32_t value);
uint32_t ns_dict_get(uint32_t dict, uint32_t key);
uint32_t ns_number_int(int64_t value);     /* autoreleased NSNumber */
int ns_is_string(uint32_t object);
uint32_t ns_data(const void *bytes, uint32_t length);   /* autoreleased NSData */
const uint8_t *ns_data_bytes(uint32_t data, uint32_t *length);
uint32_t ns_set(void);                      /* autoreleased NSMutableSet */
void ns_set_add(uint32_t set, uint32_t object);
#endif
