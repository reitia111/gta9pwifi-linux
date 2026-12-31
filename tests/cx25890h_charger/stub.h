/* SPDX-License-Identifier: GPL-2.0 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <sys/types.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef long long time64_t;
#define BIT(n) (1u<<(n))
#define GENMASK(h,l) ((~0u>>(31-(h)))&(~0u<<(l)))
#define FIELD_GET(m,v) (((unsigned)(v)&(m))/((m)&-(m)))
#define FIELD_PREP(m,v) (((unsigned)(v)*((m)&-(m)))&(m))
#define ARRAY_SIZE(a) (sizeof(a)/sizeof(*(a)))
#define min(a,b) ({__auto_type _a=(a);__auto_type _b=(b);_a<_b?_a:_b;})
#define max(a,b) ({__auto_type _a=(a);__auto_type _b=(b);_a>_b?_a:_b;})
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x,v) ((x)=(v))
#define xchg(p,v) ({__auto_type _o=*(p);*(p)=(v);_o;})
#define container_of(p,t,m) ((t*)((char*)(p)-offsetof(t,m)))
#define __init
#define __exit
#define module_param(a,b,c)
#define MODULE_PARM_DESC(a,b)
#define MODULE_DEVICE_TABLE(a,b)
#define MODULE_LICENSE(a)
#define MODULE_DESCRIPTION(a)
#define module_init(f)
#define module_exit(f)
#define IS_ERR(p) ((unsigned long)(p)>=(unsigned long)-4095)
#define PTR_ERR(p) ((int)(long)(p))
#define PTR_ERR_OR_ZERO(p) (IS_ERR(p)?PTR_ERR(p):0)
#define GFP_KERNEL 0
#define HZ 1000
#define msecs_to_jiffies(x) (x)
extern int quiet; extern char lastlog[512]; extern int nlog; extern long long T;
#define LOG(...) do{ snprintf(lastlog,512,__VA_ARGS__); nlog++; if(!quiet) printf("   [%7.1f] %s",T/1000.0,lastlog);}while(0)
#define dev_info(d,...) LOG(__VA_ARGS__)
#define dev_warn(d,...) LOG(__VA_ARGS__)
#define dev_err(d,...) LOG(__VA_ARGS__)
#define dev_err_probe(d,e,...) (e)
struct device { void *drv; };
struct regmap; struct i2c_adapter; struct i2c_client { struct device dev; struct i2c_adapter *adapter; int pd; };
#define to_i2c_client(d) container_of(d, struct i2c_client, dev)
struct i2c_client *i2c_new_dummy_device(struct i2c_adapter*,int); void i2c_unregister_device(struct i2c_client*);
int i2c_smbus_read_byte_data(struct i2c_client*,int); int i2c_smbus_write_byte_data(struct i2c_client*,int,int);
int i2c_smbus_read_word_data(struct i2c_client*,int); int i2c_smbus_write_word_data(struct i2c_client*,int,int);
int i2c_smbus_read_i2c_block_data(struct i2c_client*,int,int,u8*); int i2c_smbus_write_i2c_block_data(struct i2c_client*,int,int,const u8*);
static inline void put_unaligned_le16(u16 v,u8*p){p[0]=v;p[1]=v>>8;} static inline void put_unaligned_le32(u32 v,u8*p){for(int i=0;i<4;i++)p[i]=v>>8*i;}
static inline u16 get_unaligned_le16(const u8*p){return p[0]|p[1]<<8;} static inline u32 get_unaligned_le32(const u8*p){return p[0]|p[1]<<8|p[2]<<16|(u32)p[3]<<24;}
#define rounddown(a,b) ((a)-(a)%(b))
struct regmap_config { int reg_bits,val_bits,max_register; };
int regmap_read(struct regmap*,unsigned,unsigned*);
int regmap_update_bits(struct regmap*,unsigned,unsigned,unsigned);
int regmap_write_bits(struct regmap*,unsigned,unsigned,unsigned);
struct regmap *devm_regmap_init_i2c(struct i2c_client*,const struct regmap_config*);
#define devm_kzalloc(d,s,g) calloc(1,s)
struct work_struct { void (*fn)(struct work_struct*); };
struct delayed_work { struct work_struct work; long long at; };
#define INIT_DELAYED_WORK(w,f) init_dw(w,f)
void init_dw(struct delayed_work*,void(*)(struct work_struct*));
void schedule_delayed_work(struct delayed_work*,long); void mod_delayed_work(int,struct delayed_work*,long);
void cancel_delayed_work_sync(struct delayed_work*);
#define system_wq 0
#define system_percpu_wq 0
#define system_highpri_wq 0
#define clamp(v,l,h) min(max(v,l),h)
#define roundup(a,b) (((a)+(b)-1)/(b)*(b))
#define usleep_range(a,b) msleep(1)
struct mutex { int l; };
void mutex_init(struct mutex*); void mutex_lock(struct mutex*); void mutex_unlock(struct mutex*);
void msleep(int); time64_t ktime_get_boottime_seconds(void);
#ifndef HAVE_KT
#define HAVE_KT
#include <stdarg.h>
extern long long T;
typedef long long ktime_t;
#define __printf(a,b) __attribute__((format(printf,a,b)))
static inline ktime_t ktime_get(void){return T;}
static inline long long ktime_ms_delta(ktime_t a,ktime_t b){return a-b;}
static inline int vscnprintf(char*b,size_t n,const char*f,va_list a){int r=vsnprintf(b,n,f,a);return r<(int)n?r:(int)n-1;}
static inline int scnprintf(char*b,size_t n,const char*f,...){va_list a;va_start(a,f);int r=vscnprintf(b,n,f,a);va_end(a);return r;}
#endif
struct gpio_desc; 
#define GPIOD_IN 0
#define devm_gpiod_get(d,n,f) ((struct gpio_desc*)1)
#define gpiod_to_irq(g) 5
#define gpiod_get(d,n,f) ((struct gpio_desc*)1)
#define gpiod_put(g)
int gpiod_get_value_cansleep(struct gpio_desc*);
struct pinctrl; struct pinctrl_state; struct pinctrl_map { int x; };
struct pinctrl *pinctrl_get(struct device*); struct pinctrl_state *pinctrl_lookup_state(struct pinctrl*,const char*); int pinctrl_select_state(struct pinctrl*,struct pinctrl_state*);
#define pinctrl_put(p)
#define PIN_CONF_PACKED(a,b) 0
#define PIN_MAP_CONFIGS_GROUP(a,b,c,d,e) {0}
#define pinctrl_register_mappings(a,b) 0
#define pinctrl_unregister_mappings(a)
typedef int irqreturn_t;
int request_threaded_irq(int,void*,irqreturn_t(*)(int,void*),int,const char*,void*); void free_irq(int,void*); void disable_irq_nosync(int);
#define IRQF_TRIGGER_LOW 0
#define IRQ_HANDLED 1
#define IRQF_TRIGGER_FALLING 0
#define IRQF_ONESHOT 0
#define devm_request_threaded_irq(d,i,a,b,f,n,c) ((void)(b),0)
void disable_irq(int);
struct gpiod_lookup { int x; };
struct gpiod_lookup_table { const char*dev_id; struct gpiod_lookup table[3]; };
#define GPIO_LOOKUP(a,b,c,d) {1}
#define gpiod_add_lookup_table(x)
#define gpiod_remove_lookup_table(x)
enum power_supply_property { POWER_SUPPLY_PROP_ONLINE,POWER_SUPPLY_PROP_TEMP,POWER_SUPPLY_PROP_VOLTAGE_NOW,POWER_SUPPLY_PROP_CURRENT_NOW };
enum { POWER_SUPPLY_TYPE_MAINS,POWER_SUPPLY_TYPE_BATTERY };
union power_supply_propval { int intval; };
struct power_supply; 
struct power_supply_desc { const char*name; int type; const enum power_supply_property*properties; int num_properties; int (*get_property)(struct power_supply*,enum power_supply_property,union power_supply_propval*); };
struct power_supply { const struct power_supply_desc*desc; void*drv; };
struct power_supply_config { char**supplied_to; int num_supplicants; void*drv_data; };
struct power_supply *power_supply_get_by_name(const char*); 
int power_supply_get_property(struct power_supply*,enum power_supply_property,union power_supply_propval*);
#define power_supply_put(p)
#define power_supply_get_drvdata(p) ((p)->drv)
void power_supply_changed(struct power_supply*);
struct power_supply *devm_power_supply_register(struct device*,const struct power_supply_desc*,struct power_supply_config*);
struct thermal_zone_device; struct thermal_zone_device*thermal_zone_get_zone_by_name(const char*);
int thermal_zone_get_temp(struct thermal_zone_device*,int*);
struct backlight_device { struct device dev; }; struct backlight_device*backlight_device_get_by_name(const char*);
int backlight_get_brightness(struct backlight_device*);
#define put_device(d) ((void)(d))
enum { USB_STATE_NOTATTACHED, USB_STATE_DEFAULT=5, USB_STATE_CONFIGURED=7 }; enum usb_device_speed { USB_SPEED_UNKNOWN, USB_SPEED_HIGH=3 };
struct usb_gadget { struct device dev; int state; enum usb_device_speed speed; };
int usb_gadget_disconnect(struct usb_gadget*); int usb_gadget_connect(struct usb_gadget*);
extern int platform_bus_type; struct device*bus_find_device_by_name(int*,void*,const char*); struct device*device_find_child_by_name(struct device*,const char*);
#define dev_to_usb_gadget(d) ((struct usb_gadget*)(d))
struct attribute { int x; }; struct device_attribute { struct attribute attr; };
struct attribute_group { int x; };
#define DEVICE_ATTR_RO(n) struct device_attribute dev_attr_##n; static void*u_##n __attribute__((unused))=(void*)n##_show
#define ATTRIBUTE_GROUPS(n) static const struct attribute_group*n##_groups[] = {0}; static void*ug_##n __attribute__((unused))=(void*)n##_attrs
#define sysfs_emit(b,...) sprintf(b,__VA_ARGS__)
#define dev_get_drvdata(d) ((d)->drv)
#define i2c_set_clientdata(c,p) ((c)->dev.drv=(p))
#define i2c_get_clientdata(c) ((c)->dev.drv)
struct i2c_device_id { char name[20]; }; struct of_device_id { char compatible[128]; }; struct dev_pm_ops{int x;};
#define DEFINE_SIMPLE_DEV_PM_OPS(n,a,b) const struct dev_pm_ops n; static void*up1 __attribute__((unused))=(void*)a,*up2 __attribute__((unused))=(void*)b
#define pm_sleep_ptr(p) (p)
struct i2c_driver { struct { const char*name; const struct of_device_id*of_match_table; const struct attribute_group**dev_groups; const struct dev_pm_ops*pm; } driver; int(*probe)(struct i2c_client*); void(*remove)(struct i2c_client*); void(*shutdown)(struct i2c_client*); const struct i2c_device_id*id_table; };
#define i2c_add_driver(d) ((void)(d),0)
#define i2c_del_driver(d) ((void)(d))
typedef int64_t s64;
#define static_assert _Static_assert
#define ktime_to_ms(t) (t)
#define strscpy(d,s) snprintf(d,sizeof(d),"%s",s)
#define min_t(t,a,b) min((t)(a),(t)(b))
