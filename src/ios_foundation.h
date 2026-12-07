/* Host Foundation helpers shared with the other iOS host modules. */
#ifndef IOS_FOUNDATION_H
#define IOS_FOUNDATION_H
#include <stdint.h>
#include "ios_host.h"

void ios_foundation_init(void);
char *ns_utf8(ios_va string);            /* malloc'd UTF-8 copy */
ios_va ns_string(const char *utf8);      /* autoreleased NSString */
ios_va ns_array(void);                   /* autoreleased NSMutableArray */
void ns_array_add(ios_va array, ios_va object);
ios_va ns_array_count(ios_va array);
ios_va ns_array_at(ios_va array, ios_va index);
ios_va ns_dict(void);                    /* autoreleased NSMutableDictionary */
void ns_dict_set(ios_va dict, ios_va key, ios_va value);
ios_va ns_dict_get(ios_va dict, ios_va key);
ios_va ns_number_int(int64_t value);     /* autoreleased NSNumber */
int ns_is_string(ios_va object);
ios_va ns_data(const void *bytes, uint32_t length);   /* autoreleased NSData */
const uint8_t *ns_data_bytes(ios_va data, uint32_t *length);
ios_va ns_set(void);                      /* autoreleased NSMutableSet */
void ns_set_add(ios_va set, ios_va object);
ios_va ns_file_url(const char *path, int directory);   /* autoreleased file NSURL */
#endif
