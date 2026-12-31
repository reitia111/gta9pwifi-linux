// SPDX-License-Identifier: GPL-2.0
// Simulated CX25890H, charger, battery and scheduler with virtual time. Includes the driver source itself.
#include <stddef.h>
#include "cx25890h_main.c"
#ifndef ICHG_CODE
#define ICHG_CODE(m) ((m)/64)
#define IIN_CODE(m) (((m)-100)/50)
#endif
int quiet=1, nlog; char lastlog[512]; long long T; int platform_bus_type;
static int fails, checks;
#define OK(c,...) do{checks++; if(!(c)){fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("  (last log: %.90s)\n",lastlog);} }while(0)
enum src { NONE, QC, PLAIN5, PC, PC_ASLEEP, APPLE, REFUSE_OFF, TWELVE, SEVEN, WOBBLE, WEAK, SAG, PDC, PC_PD };
static struct { u8 r[0x16]; enum src src; int vbus; long long wd_at, hello_since, adc_done, det_done, off_until; bool pullup, irq_pending, crashed, dead; int hvstate; int ocp; } H;
static int gap=400, blink, events, offline; static long long blip_at=-1, off_at; static int blip_ms; static int trig, trig_ms, trig_back, asked_pc, asked_any, stuck, hi_ms, hi_max; static long long back_at=-1, pulled; static enum src trig_src; // gap: no power good for so long while the chip detects
static struct { int temp,uv,ua; bool gone, frozen, fz; int board; bool board_gone, board_fz; bool screen; int soc, cool; } B; static void heat_world(void); static long long unplugged_at; static bool gd_latched, stuck9; static bool line_stuck, no_pull, pulled_up;
static struct usb_gadget G; static int host_ms, addr_ms=100, said9; static struct i2c_client CL; static struct backlight_device BL; static struct power_supply bat, *chg;
static const struct power_supply_desc batd={.name="battery",.type=POWER_SUPPLY_TYPE_BATTERY};
static struct delayed_work *W[8]; static int nw; static int ops, fail_from=-1, fail_n; static bool irqoff, inirq;
static bool ever9, ever_dp_on_pc; static int max_iin9, max_ichg, max_vbus; static int mtx; static long long wfeeds;
static bool wd_resets_dpdm=true; static int wd_resets, adc_dead, adc_wrong, therm, over; static long long unplug_at=-1, suspend_at=-1;
static struct cx25890h *cx(void){return CL.dev.drv;}
static void step(int ms);
// ---- USB PD: the CPS8851 and the charger at the other end
enum { S_SILENT, S_CAPS, S_WAITREQ, S_TRANS, S_READY, S_RESET };
static struct { u8 r[256]; int alert, mask; bool irq_on; irqreturn_t (*fn)(int,void*); void*arg; bool in; } P;
static struct { u32 offer[7]; int n, st, vset, obj, tx_id, rx_id, count; long long at, off_until, ring_at; int reply; long long reply_at; int hard, soft, got9, bad_request, swaps, nogoodcrc;
	int accept_ms, trans_ms; bool refuse, mute, never_ready, ignore5, ignorehr, twelve, was, got9pc, silent_start, chatty, half, talks; int selfreset_ms, drop9_ms, flip, rp; long long on9_at; long long cc_open; int maxobj; } Q;
static struct i2c_client PC_; static int pd_clients, vconn_seen, rp_seen; static long long slow_until, host_at;
static int plugged(void);
#define FX(mv,ma) (((mv)/50)<<10|(ma)/10)
static void pd_default(void){ memset(&P,0,sizeof P); memset(&Q,0,sizeof Q); P.r[0]=0x5c;P.r[1]=0x31;P.r[2]=0x51;P.r[3]=0x88; P.r[0x1a]=0x0a; P.r[0x9c]=0x83; Q.offer[0]=FX(5000,3000)|0x28000000; Q.offer[1]=FX(9000,3000);Q.offer[2]=FX(15000,3000);Q.offer[3]=FX(20000,4500);Q.offer[4]=0xc0dc213c;Q.n=5; Q.vset=5100;Q.silent_start=true;Q.talks=true;Q.accept_ms=5;Q.trans_ms=60;Q.rp=3; vconn_seen=rp_seen=pd_clients=0; }
static bool chip_hears(void){ return plugged()&&(P.r[0x9b]&0x20)&&(P.r[0x2f]&1)&&P.r[0x1a]==0x0a; }
static void q_reset(int ms){ Q.st=S_RESET; Q.vset=0; Q.at=T+ms; Q.tx_id=0;Q.rx_id=-1;Q.reply=0; }
static void q_send(int type,const u32*d,int n){ if(!chip_hears()||(P.alert&4)){ Q.nogoodcrc++; return; } u16 h=(type&31)|1<<5|2<<6|1<<8|Q.tx_id<<9|n<<12; Q.tx_id=(Q.tx_id+1)&7; P.r[0x30]=3+4*n;P.r[0x31]=0;P.r[0x32]=h;P.r[0x33]=h>>8;for(int i=0;i<n;i++)put_unaligned_le32(d[i],P.r+0x34+4*i); P.alert|=4; }
static void q_chat(void){ static const int c[]={8,9,10,11,7,20}; static int k; q_send(c[k++%6],0,0); }
static void q_got(u16 h,const u8*d){ int t=h&31,n=(h>>12)&7,id=(h>>9)&7; if(!n&&t==13){ Q.soft++; Q.tx_id=0;Q.rx_id=-1; Q.reply=3;Q.reply_at=T+3; Q.st=S_CAPS;Q.at=T+30;Q.count=0; return; }
	if(id==Q.rx_id) return; Q.rx_id=id;
	if(n==1&&t==2){ u32 r=get_unaligned_le32(d); int o=r>>28, ma=((r>>10)&1023)*10; Q.maxobj=max(Q.maxobj,o); if(o<1||o>Q.n||ma>(Q.offer[o-1]&1023)*10||ma>3000||(o>1&&(Q.offer[o-1]>>10&1023)*50!=9000)||(o==2&&ma>1670)){Q.bad_request++;}
		if(Q.mute&&o>1) {Q.st=S_READY;return;} if(Q.ignore5&&o==1&&Q.vset>8000) return; if(Q.refuse&&o>1){ Q.reply=4;Q.reply_at=T+Q.accept_ms;Q.st=S_READY;return; }
		Q.obj=o; Q.reply=3; Q.reply_at=T+Q.accept_ms; Q.st=S_TRANS; Q.at=T+Q.accept_ms+Q.trans_ms; } 
	if(!n&&t==4) Q.swaps++; }
static void pd_world(void){ // one ms
	bool pl=plugged()&&Q.talks; int cc=0; if(P.r[0x1c]&1) vconn_seen++; if((P.r[0x1a]&3)==1||(P.r[0x1a]&12)==4||(P.r[0x1a]&0x40)) rp_seen++;
	if(plugged()&&(P.r[0x9b]&0x20)&&P.r[0x1a]==0x0a) cc=Q.flip?Q.rp<<2:Q.rp;
	// a computer on the data lines, as dwc3 reports it: a bus reset changes the state only if a speed is known; then the speed, and the state with the address
	if(((H.src==PC&&H.vbus>3900)||(host_at&&T>=host_at))&&H.pullup){ host_ms++; if(host_ms==150&&G.speed) G.state=USB_STATE_DEFAULT; if(host_ms==160) G.speed=USB_SPEED_HIGH; if(host_ms==160+addr_ms) G.state=USB_STATE_CONFIGURED; } else host_ms=0;
	if(cc!=P.r[0x1d]){ P.r[0x1d]=cc; if(P.r[0x9b]&0x20) P.alert|=1; }
	if(P.r[0x1a]==0x0f){ if(!Q.cc_open)Q.cc_open=T; if(T-Q.cc_open>=100&&Q.vset&&pl) q_reset(1<<29); } else { if(Q.cc_open&&T-Q.cc_open>=100&&pl) q_reset(300); Q.cc_open=0; }
	if(pl&&!Q.was) { q_reset(0); }
	if(!pl){ Q.st=S_SILENT; Q.on9_at=0; if(plugged()&&!Q.vset) Q.vset=5100; } Q.was=pl; if(!pl) return;
	if(Q.reply&&T>=Q.reply_at){ q_send(Q.reply,0,0); Q.reply=0; }
	switch(Q.st){
	case S_RESET: if(T>=Q.at){ Q.vset=5100; Q.st=S_CAPS; Q.at=T+250; Q.count=0; } break;
	case S_CAPS: if(T>=Q.at){ if(chip_hears()){ q_send(1,Q.offer,Q.n); Q.st=S_WAITREQ; Q.at=T+28; } else { Q.at=T+150; if(++Q.count>50) Q.st=S_SILENT; } } break;
	case S_WAITREQ: if(T>=Q.at){ Q.hard++; P.alert|=8; P.r[0x2f]=0; q_reset(800); } break;
	case S_TRANS: if(T>=Q.at){ if(Q.never_ready&&Q.obj>1){Q.st=S_READY;break;} Q.vset=Q.obj==1?5100:Q.twelve?12000:9100; Q.st=S_READY; Q.on9_at=Q.obj>1?T:0; Q.got9|=Q.obj>1; if(H.src==PC_PD&&Q.obj>1) Q.got9pc=true; q_send(6,0,0);} break;
	case S_READY: if(Q.chatty&&T%700==0) q_chat();
		if(Q.on9_at&&Q.selfreset_ms&&T-Q.on9_at==Q.selfreset_ms){ Q.hard++; P.alert|=8; P.r[0x2f]=0; q_reset(800); }
		if(Q.on9_at&&Q.drop9_ms&&T-Q.on9_at==Q.drop9_ms){ if(Q.half) Q.offer[1]=FX(9000,1500); else Q.n=1; q_send(1,Q.offer,Q.n); Q.st=S_WAITREQ; Q.at=T+28; } break; } }
static int vb_base(void){ if(stuck9) return 9100; if(H.src==PDC||H.src==PC_PD) return T<H.off_until?0:Q.vset; return H.src==NONE||T<H.off_until?0:5100; }
static int plugged(void){ return H.src==PDC||H.src==PC_PD; }
static void defaults(void){ // what the watchdog resets to
	H.r[0]=(H.r[0]&0xc0)|0x08; H.r[2]=0x19; H.r[3]=0x1a; H.r[4]=0x20; H.r[6]=0x5e; H.r[7]=0x9d; H.r[0xd]=0x12; H.r[0xf]|=0x80; H.r[0x10]|=0x80; if(wd_resets_dpdm) H.r[0x15]=0; H.wd_at=0; H.r[0xc]|=0x80; }
static int detect_type(void){ // the tablet's own pull-up turns a wall charger into "non-standard"
	switch(H.src){case PC:case PC_ASLEEP:case PC_PD:return 1;case NONE:return 0;case APPLE:return 6;default:return H.pullup?6:3;} }
static void do_detect(void){ int t=detect_type(); H.r[0xb]=(H.r[0xb]&0x1f)|(t<<5); H.r[0]=(H.r[0]&0xc0)|(t==1?8:t==6?0x2e:0x3f); H.r[0x13]=0x40|min(H.r[0]&63,0x25); }
static void chip(void){
	u8 d=H.r[0x15]&0xfc; bool hv=H.src==QC||(H.src>=REFUSE_OFF&&H.src<PDC); 
	if((H.src==PC||H.src==PC_ASLEEP)&&(d>>5)>=2) ever_dp_on_pc=true;
	if(d==0x40){ if(!H.hello_since) H.hello_since=T; if(hv&&!H.pullup&&T-H.hello_since>=1250) H.hvstate=1; }
	else H.hello_since=0;
	if(!d||d==0x24){ if(d==0x24||T%7==0) H.hvstate=0; }
	if(blip_at>=0&&T>=blip_at){ blip_at=-1; H.off_until=T+blip_ms; }
	if(blink&&H.hvstate&&d==0xa8){ H.off_until=T+blink; blink=0; }
	if((H.src==PC||H.src==PC_ASLEEP)&&d==0xa8) asked_pc++;
	if(d==0xa8) asked_any++;
	if((trig==1&&H.det_done)||(trig==2&&d==0x40)||(trig==3&&d==0xa8)){ trig=0; unplug_at=T+trig_ms; pulled=unplug_at; if(trig_back) back_at=unplug_at+trig_back; }
	if(back_at>=0&&T>=back_at){ back_at=-1; H.src=trig_src; }
	int v=vb_base(); if(H.src==NONE) H.hvstate=0;
	if((stuck||(H.hvstate && d==0xa8)) && v){ switch(H.src){
		case REFUSE_OFF: H.off_until=T+7000; v=0; H.hvstate=0; break; case TWELVE: v=12000;break; case SEVEN: v=7000;break;
		case WOBBLE: v=9000+((T/160)%2?0:-900); break; case SAG: v=(H.r[0]&63)>18?7900:9000; break; 
		case WEAK: v=9000; break; default: v=over?10000:9100; } ever9|=v>8000; }
	if(v>8000) ever9=true;
	if(H.vbus<v) H.vbus=min(v,H.vbus+60); else if(H.vbus>v) H.vbus=v?max(v,H.vbus-40):v;
	if(H.vbus>max_vbus) max_vbus=H.vbus;
	int ovp=(H.r[0xf]&0x80)?((H.r[0x10]&0x80)?14000:6500):((H.r[0x10]&0x80)?10500:5500);
	bool pg=H.vbus>3900 && H.vbus<ovp && !(gap&&H.det_done); if(H.vbus>=ovp)H.ocp++;
	bool was=H.r[0xb]&4; H.r[0xb]=(H.r[0xb]&~4)|(pg?4:0);
	if(pg&&!was){ do_detect(); }
	if(pg!=was) H.irq_pending=true; if(!pg&&!H.det_done){ H.r[0xb]&=0x1f; H.r[0x13]&=0xc0; } if(H.vbus>3900) H.r[0x11]|=0x80; else if(!gd_latched) H.r[0x11]&=0x7f;
	H.r[0xb]=(H.r[0xb]&~0x18)|(pg&&(H.r[3]&0x10)?0x10:0);
	int vin=(H.r[0xd]&0x80)?2600+100*(H.r[0xd]&0x7f):4600;
	bool vd=H.vbus<vin||(H.src==WEAK&&(H.r[0]&63)>22&&H.vbus>8000);
	H.r[0x13]=(H.r[0x13]&0x3f)|(vd?0x80:0)|0x40; if(!(H.r[2]&0x10)) H.r[0x13]=(H.r[0x13]&0xc0)|(H.r[0]&63);
	if(H.adc_done&&T>=H.adc_done){ H.adc_done=0; if(!adc_dead){H.r[2]&=0x7f; if(H.vbus>3900) H.r[0x11]=0x80|(H.vbus-2600)/100; H.r[0xe]=(therm?0x80:0)|((B.uv/1000+30+(adc_wrong?600:0)-2304)/20); H.r[0x12]=(H.r[4]&0x7f)*64/50;} }
	if(H.det_done&&T>=H.det_done){ H.det_done=0; H.r[2]&=~2; if(!gap) do_detect(); H.irq_pending=true; }
	if(H.wd_at&&T>=H.wd_at){ defaults(); wd_resets++; }
	if(H.vbus>8000&&(H.r[0]&63)>IIN_CODE(1700)){ hi_ms++; hi_max=max(hi_max,hi_ms); }
	if(H.vbus>8000){ max_iin9=max(max_iin9,100+50*(H.r[0]&63)); } max_ichg=max(max_ichg,64*(H.r[4]&0x7f));
	if(B.uv && !B.frozen && T%1000==0) { B.ua=(T/1000%2)*1000+1500000; }
}
static int io(void){ step(1); ops++; if(H.dead) return -EIO; if(fail_from>=0&&ops>fail_from&&ops<=fail_from+fail_n) return -EIO; return 0; }
static int pio(void){ int e=io(); if(!pd_clients) {printf("PD chip used after close\n");abort();} if(slow_until>T) step(40); return e; }
struct i2c_client*i2c_new_dummy_device(struct i2c_adapter*a,int n){ pd_clients++; if(pd_clients>1)abort(); return &PC_; } void i2c_unregister_device(struct i2c_client*c){ pd_clients--; }
int gpiod_get_value_cansleep(struct gpio_desc*g){ return pulled_up&&!line_stuck&&!(P.alert&P.mask); }
struct pinctrl*pinctrl_get(struct device*d){return (void*)1;} struct pinctrl_state*pinctrl_lookup_state(struct pinctrl*p,const char*n){return (void*)(long)(strcmp(n,"pd-on")?2:1);} int pinctrl_select_state(struct pinctrl*p,struct pinctrl_state*s){ pulled_up=s==(void*)1&&!no_pull; return 0; }
int request_threaded_irq(int i,void*a,irqreturn_t(*f)(int,void*),int fl,const char*n,void*arg){ P.fn=f;P.arg=arg;P.irq_on=true;return 0; } void free_irq(int i,void*a){P.irq_on=false;} void disable_irq_nosync(int i){P.irq_on=false;}
int i2c_smbus_read_byte_data(struct i2c_client*c,int r){ int e=pio(); return e?e:P.r[r]; }
int i2c_smbus_read_word_data(struct i2c_client*c,int r){ int e=pio(); return e?e:r==0x10?P.alert:r==0x12?P.mask:P.r[r]|P.r[r+1]<<8; }
int i2c_smbus_write_word_data(struct i2c_client*c,int r,int v){ int e=pio(); if(e)return e; if(r==0x10)P.alert&=~v; else if(r==0x12)P.mask=v; else abort(); return 0; }
int i2c_smbus_read_i2c_block_data(struct i2c_client*c,int r,int n,u8*b){ int e=pio(); if(e)return e; if(n>32||n<1)abort(); memcpy(b,P.r+r,n); return n; }
int i2c_smbus_write_i2c_block_data(struct i2c_client*c,int r,int n,const u8*b){ int e=pio(); if(e)return e; if(r!=0x51||n>31)abort(); memcpy(P.r+r,b,n); return 0; }
int i2c_smbus_write_byte_data(struct i2c_client*c,int r,int v){ int e=pio(); if(e)return e; if(r==0x80||r==0x81||r==0x87||r==0x88||r==0x8d){printf("write to %02x\n",r);abort();}
	if(r==0xa0){ u8 id[4]; memcpy(id,P.r,4); memset(P.r,0,256); memcpy(P.r,id,4); P.r[0x1a]=0x0a;P.r[0x9c]=0x83;P.r[0x9b]=0x80;P.alert=2;P.mask=0; return 0; }
	P.r[r]=v;
	if(r==0x50){ if((v&7)==5){ P.r[0x2f]=0;P.mask=0;P.alert|=0x40; Q.hard++; if(plugged()&&Q.talks&&!Q.ignorehr) q_reset(900); }
		else if(plugged()&&Q.talks&&Q.st!=S_SILENT&&Q.vset&&P.r[0x1a]==0x0a){ P.alert|=0x40; q_got(P.r[0x52]|P.r[0x53]<<8,P.r+0x54); } else P.alert|=0x10; }
	return 0; }
int regmap_read(struct regmap*m,unsigned r,unsigned*v){ if(r>0x15)abort(); if(io())return -EIO; *v=H.r[r]; if(r==0xc)H.r[0xc]=0x05; return 0; }
static int wr(unsigned r,unsigned mask,unsigned v){ if(io())return -EIO; if(io())return -EIO; u8 o=H.r[r],n=(o&~mask)|(v&mask); 
	if(r==0xf||r==0x10||r==0xe) n=(o&0x7f)|(n&0x80);
	if(r==3&&(n&0x40)){ n&=~0x40; if(H.r[7]&0x30){int w=(H.r[7]>>4)&3; H.wd_at=T+(w==1?40000:w==2?80000:160000);} wfeeds++; }
	H.r[r]=n; if(r==2){ if((n&0x80)&&!(o&0x80)) H.adc_done=T+300; if((n&2)&&!(o&2)) H.det_done=T+(gap?gap:400); }
	if(r!=3||1){ int w=(H.r[7]>>4)&3; if(!w) H.wd_at=0; else if(!H.wd_at||r==7) H.wd_at=T+(w==1?40000:w==2?80000:160000); } return 0; }
int regmap_update_bits(struct regmap*m,unsigned r,unsigned a,unsigned b){ if((H.r[r]&a)==(b&a)&&!(a&0x40&&r==3)) return io(); return wr(r,a,b);} 
int regmap_write_bits(struct regmap*m,unsigned r,unsigned a,unsigned b){return wr(r,a,b);} 
struct regmap*devm_regmap_init_i2c(struct i2c_client*c,const struct regmap_config*g){return (void*)1;}
void init_dw(struct delayed_work*w,void(*f)(struct work_struct*)){w->work.fn=f;w->at=-1;W[nw++]=w;}
void schedule_delayed_work(struct delayed_work*w,long d){if(w->at<0)w->at=T+d;} void mod_delayed_work(int q,struct delayed_work*w,long d){w->at=T+d;}
void cancel_delayed_work_sync(struct delayed_work*w){w->at=-1;}
static struct mutex*held; void mutex_init(struct mutex*m){m->l=0;} void mutex_lock(struct mutex*m){if(m->l){printf("DEADLOCK\n");abort();}m->l=1;} void mutex_unlock(struct mutex*m){m->l=0;}
time64_t ktime_get_boottime_seconds(void){return T/1000;}
void disable_irq(int i){irqoff=true;}
struct power_supply*power_supply_get_by_name(const char*n){bat.desc=&batd;return B.gone?NULL:&bat;}
int power_supply_get_property(struct power_supply*p,enum power_supply_property q,union power_supply_propval*v){v->intval=q==POWER_SUPPLY_PROP_TEMP?B.temp:q==POWER_SUPPLY_PROP_VOLTAGE_NOW?B.uv:B.ua;return 0;}
void power_supply_changed(struct power_supply*p){ events++; if(!cx()->online){ offline++; off_at=T; unplugged_at=T+500; } }
struct power_supply*devm_power_supply_register(struct device*d,const struct power_supply_desc*s,struct power_supply_config*c){chg=calloc(1,sizeof*chg);chg->desc=s;chg->drv=c->drv_data;return chg;}
struct thermal_zone_device*thermal_zone_get_zone_by_name(const char*n){ if(!strcmp(n,"pm6125-thermal")) return B.board_gone?(void*)-19L:(void*)1; return !strcmp(n,"mdm-core0-thermal")?(void*)3:(void*)2; } int thermal_zone_get_temp(struct thermal_zone_device*z,int*t){*t=z==(void*)1?B.board*100+(B.board_fz?0:(int)(T/1000%4)*15):z==(void*)2?B.soc*100:(B.cool?B.cool:B.board+40)*100;return 0;}
struct backlight_device*backlight_device_get_by_name(const char*n){return &BL;} int backlight_get_brightness(struct backlight_device*b){return B.screen;}
int usb_gadget_disconnect(struct usb_gadget*g){H.pullup=false;g->state=0;return 0;} int usb_gadget_connect(struct usb_gadget*g){H.pullup=true;return 0;}
struct device*bus_find_device_by_name(int*b,void*x,const char*n){return &G.dev;} struct device*device_find_child_by_name(struct device*d,const char*n){return &G.dev;}
// one ms of the world. Interrupts run at any time, works only from run()
static void step(int ms){ while(ms--){ T++; if(unplug_at>=0&&T>=unplug_at){H.src=NONE;unplug_at=-1;} chip(); pd_world(); if(unplugged_at&&T>=unplugged_at){ unplugged_at=0; if(!H.crashed&&chg&&!cx()->online) { if(G.state) G.state=0; } /* usb-unplugged.service: the speed stays, as in dwc3 */ } if(T%1000==0) heat_world(); if(nw>3&&!H.crashed&&!P.in&&W[3]->at>=0&&W[3]->at<=T&&!PD_LOCK){P.in=true;W[3]->at=-1;W[3]->work.fn(&W[3]->work);P.in=false;} if(P.irq_on&&!gpiod_get_value_cansleep(0)&&!P.in&&!H.crashed&&!PD_LOCK){P.in=true;P.fn(6,P.arg);P.in=false;} if(H.irq_pending&&!irqoff&&!inirq&&!H.crashed&&cx()&&chg){inirq=true;H.irq_pending=false;cx_interrupt(5,cx());inirq=false;} if(nw>2&&!H.crashed&&!inirq&&W[2]->at>=0&&W[2]->at<=T){inirq=true;W[2]->at=-1;W[2]->work.fn(&W[2]->work);inirq=false;} } }
void msleep(int ms){step(ms);} 
static void run(long long ms){ long long e=T+ms; while(T<e){ if(!H.crashed) for(int i=0;i<nw;i++) if(i!=3&&W[i]->at>=0&&W[i]->at<=T){ W[i]->at=-1; W[i]->work.fn(&W[i]->work);} step(1);} }
static void boot(enum src s){ memset(&H,0,sizeof H); memset(&B,0,sizeof B); memset(&G,0,sizeof G); memset(&CL,0,sizeof CL); nw=0; T=100000; line_stuck=no_pull=pulled_up=false; chg=NULL; irqoff=false; inirq=false; ops=0; fail_from=-1; fail_n=0; ever9=ever_dp_on_pc=false; max_iin9=max_ichg=max_vbus=0; adc_dead=adc_wrong=therm=over=0; wd_resets=0; wd_resets_dpdm=true; unplug_at=-1; nlog=0; unplugged_at=0; gap=400; blink=events=offline=0; blip_at=-1; trig=0; back_at=-1; asked_pc=asked_any=stuck=hi_ms=0; offline=0;
	pd_default(); slow_until=host_at=0; host_ms=0; addr_ms=100; Q.was=true; fast_qc=true; fast_look=false;
	fast=true; fast_s=0; guard=true; test_temp=250; B.temp=250;B.uv=3850000;B.ua=1300000;B.board=330;B.soc=450;B.screen=true;
	H.pullup=true; H.src=s; H.r[0x14]=0x1e; defaults(); H.r[0]=0x2e; H.r[0xc]=5; H.r[5]=0x13; step(300);
	if(cx_probe(&CL)) {printf("probe failed\n");exit(1);} chg=chg; }
static bool clean(void){ return !pd_clients&&!(H.r[0x15]&0xfc)&&H.vbus<=5600&&!cx()->fast.active&&!cx()->fast.dirty&&H.pullup; }
static bool on9(void){ return cx()->fast.on&&H.vbus>8600; }
static void normal(const char*n){ OK(clean(),"%s: not clean dpdm=%02x vbus=%d act=%d dirty=%d",n,H.r[0x15],H.vbus,cx()->fast.active,cx()->fast.dirty); OK(H.r[4]==0x20&&(H.r[6]>>2)==23,"%s: r4=%02x r6=%02x",n,H.r[4],H.r[6]); OK((H.r[2]&0x18)==0x18,"%s r2=%02x",n,H.r[2]); OK((H.r[0xf]&0x80)&&(H.r[0x10]&0x80),"%s ovp",n); }
#define T_(name) printf("- %s\n",name)
static void pdboot(enum src s){ boot(s); fast_qc=false; }
static void sane(const char*n){ OK(!vconn_seen&&!rp_seen,"%s: tried to supply power",n); OK(!Q.bad_request&&Q.maxobj<=2,"%s: asked for the wrong thing (%d, %d)",n,Q.maxobj,Q.bad_request); OK(!Q.got9pc,"%s: 9 V from a computer",n); OK(max_vbus<=9200||Q.twelve,"%s: %d mV",n,max_vbus); }
// ---- heat: a rough model of the tablet, see heat.py. Watts, degrees.
static struct { bool on; double board, cas, bat, amb, ra, p, share, I; int k; double off; int stuck_at; double lost5; } TH;
static void heat_world(void){ if(!TH.on) return; double v=B.uv/1e6, eff=.90; bool nine=H.vbus>8000; double vin=H.vbus/1000.0, iin=nine?.1+.05*(H.r[0]&63):1.95, ich=.064*(H.r[4]&0x7f)*.96; if(vin<4) iin=0; if(!nine) eff=.91;
	double i=min(ich,(vin*iin*eff-TH.p)/v); double pin=max(0.0,(i*v+TH.p)/eff), loss=pin*(1-eff), q=(TH.board-TH.cas)/3.6; TH.I=i;
	TH.board+=(TH.p*TH.share+loss-q)/70; TH.cas+=(q+TH.p*(1-TH.share)+(TH.bat-TH.cas)/2-(TH.cas-TH.amb)/TH.ra)/420; TH.bat+=(i*i*.09-(TH.bat-TH.cas)/2)/300;
	TH.k=(TH.k*1103515245u+12345)&0x7fffffff; double n=((TH.k>>8)%400-200)/1000.0; if(!TH.stuck_at) B.board=(int)((TH.board+n+TH.off)*10); B.soc=(int)((TH.board+4+TH.p*2.5)*10); B.cool=(int)((TH.board+3+TH.p*.6)*10); B.temp=(int)(TH.bat*2)*5; B.ua=(int)(i*1e6)+(int)(T/1000%2)*1000; }
static void load(double p,double s,bool scr){ TH.p=p;TH.share=s;B.screen=scr; }
static void heatboot(double p,double s,bool scr,double amb,double ra){ pdboot(PDC); memset(&TH,0,sizeof TH); TH.k=7; TH.amb=amb;TH.ra=ra; load(p,s,scr); TH.cas=amb+ra*1.9;TH.board=TH.cas+3.6*1.5;TH.bat=TH.cas; B.uv=3950000; B.board=TH.board*10; B.temp=TH.bat*10; TH.on=true; }
static double five(void){ return min(2.048*.96,(5.1*1.95*.91-TH.p)/(B.uv/1e6)); }
static void heat_tests(void){
	T_("heat: 90 minutes in each situation"); struct{const char*n;double p,s;bool scr;double amb,ra;}h[]={{"screen on, idle",3.4,.5,1,23,1.5},{"video",4.5,.6,1,23,1.5},{"heavy load",7.5,.55,1,23,1.5},{"screen off",1,.8,0,23,1.5},{"idle, 32 C room",3.4,.5,1,32,1.5},{"screen off, 32 C room",1,.8,0,32,1.5},{"idle on a blanket",3.4,.5,1,23,3.5},{"screen off on a blanket",1,.8,0,23,3.5},{"heavy on a blanket",7.5,.55,1,23,3.5}};
	for(int i=0;i<9;i++){ heatboot(h[i].p,h[i].s,h[i].scr,h[i].amb,h[i].ra); double pk=0,mah=0,m5=0,lvlsum=0; int w0=0,steps=0,last=-1,slower=0,n9=0; for(int t=0;t<5400;t++){ run(1000); pk=max(pk,on9()?TH.board:0); mah+=TH.I/3.6; m5+=five()/3.6; if(on9()){ n9++; if(t>120&&TH.I<five()-.02) slower++; if(t>1800){ int c=H.r[4]&0x7f|(H.r[0]&63)<<8; if(last>=0&&c!=last) steps++; last=c; } } }
		printf("  %-24s %4.0f mAh, at 5 V %4.0f; board %.1f C at the end, %.1f C at most at 9 V, back %.1f, battery %.1f; %d changes in the last hour; 9 V for %d min: %s\n",h[i].n,mah,m5,TH.board,pk,TH.cas,TH.bat,steps,n9/60,cx()->fast.why); OK(pk<47.3,"%s: %.1f C",h[i].n,pk); OK(!slower,"%s: slower than at 5 V for %d s",h[i].n,slower); OK(steps<120,"%s: hunting, %d",h[i].n,steps); OK(mah>=m5*.985,"%s: less than at 5 V",h[i].n); OK(on9()||clean(),"state"); sane("heat"); TH.on=false; }
	T_("heat: screen on and off every 10 minutes, load in bursts of 5 minutes: no jumps");
	for(int k=0;k<2;k++){ heatboot(3.4,.5,1,28,1.5); run(180000); double jump=0,pk=0; int ps=cx()->fast.set; for(int t=0;t<7200;t++){ if(k==0) load(t/600%2?1:3.4,t/600%2?.8:.5,!(t/600%2)); else load(t/300%2?6.5:3.4,.55,1); run(1000); if(on9()){ jump=max(jump,(double)abs(cx()->fast.set-ps)); ps=cx()->fast.set; pk=max(pk,TH.board);} } printf("  %s: board %.1f C at most at 9 V, level moves by %.0f of 1000 at most in a second\n",k?"bursts":"screen",pk,jump); OK(jump<=100&&pk<47.3,"jump %.0f, %.1f",jump,pk); TH.on=false; }
	T_("heat: the screen alone moves nothing at once"); heatboot(3.4,.5,1,25,1.5); run(2400000); { int a=cx()->fast.set; B.screen=false; run(2000); OK(abs(cx()->fast.set-a)<=70,"screen off: %d to %d",a,cx()->fast.set); run(600000); int b=cx()->fast.set; OK(b>a||a==1000,"no more with the screen off: %d, %d",a,b); B.screen=true; run(2000); OK(abs(cx()->fast.set-b)<=110,"screen on"); printf("  level %d with the screen on, %d with it off\n",a,b); } TH.on=false;
	T_("heat: board sensor stuck, too low, too high"); heatboot(3.4,.5,1,23,1.5); run(200000); TH.stuck_at=1; B.board_fz=true; run(310000); run(3000); normal("stuck sensor"); OK(!strcmp(cx()->fast.why,"board temperature does not change"),"%s",cx()->fast.why); ever9=false; run(1000000); OK(!ever9,"again with a stuck sensor"); printf("  stuck: %s, board really %.1f C\n",cx()->fast.why,TH.board); TH.on=false;
	for(int o=-5;o>=-30;o-=5){ heatboot(6.5,.55,1,23,1.5); TH.off=o; double pk=0; for(int t=0;t<5400;t++){run(1000); if(on9())pk=max(pk,TH.board);} printf("  %d C wrong under heavy load: 9 V up to %.1f C, battery %.1f, %s\n",o,pk,TH.bat,cx()->fast.why); OK(TH.bat<45,"battery %.1f",TH.bat); if(o<=-20) OK(!on9(),"wrong sensor believed"); TH.on=false; }
	heatboot(3.4,.5,1,23,1.5); TH.off=10; run(600000); OK(!on9()||cx()->fast.set<=100,"reads too high"); TH.on=false;
	T_("processor near its limit, battery warm"); pdboot(PDC); run(150000); OK(cx()->fast.set==1000,"full"); B.soc=800; run(120000); OK(abs(cx()->fast.set-500)<70,"soc 80: %d",cx()->fast.set); B.soc=880; run(120000); OK(on9()&&!cx()->fast.set&&(H.r[4]&0x7f)==32,"soc 88"); B.soc=450; run(200000); OK(cx()->fast.set==1000,"soc back"); B.board=400; run(900000); B.temp=415; run(60000); OK(abs(cx()->fast.set-500)<70,"battery 41.5: %d",cx()->fast.set); B.temp=435; run(60000); OK(on9()&&!cx()->fast.set,"battery 43.5");
	T_("nearly full"); pdboot(PDC); run(150000); B.uv=4200000; run(60000); OK(on9(),"ended too early"); B.frozen=true; for(int i=0;i<50;i++){B.ua=900000+i%2*1000; run(1000);} normal("nearly full"); OK(!strcmp(cx()->fast.why,"battery nearly full"),"%s",cx()->fast.why); B.uv=4100000; ever9=false; for(int i=0;i<900;i++){B.ua=900000+i%2*1000; run(1000);} OK(!ever9,"started again near full");
	T_("start of the system"); pdboot(PDC); { long long s=T; (void)s; } for(int w=0;w<2;w++){ pdboot(PDC); T=w?85000:5000; for(int i=0;i<nw;i++)W[i]->at=W[i]->at>=0?T+1000:-1; Q.was=true; H.wd_at=0; cx()->polled=cx()->changed=cx()->fast.plugged=T/1000; run(89000-T); OK(!ever9&&!Q.soft,"too early"); run(60000); OK(on9(),"not after the start"); }
	T_("interrupt line: dead from the start, dead later, no pull-up"); printf("  polled: ");
	for(int k=0;k<3;k++)for(int a=2;a<=24;a+=11){ pdboot(PDC); Q.accept_ms=a; if(k==0)line_stuck=true; if(k==1)no_pull=true; if(k==2) run(8000); for(int d=0;k==2&&d<1;d++){ run(3000+a*7); line_stuck=true; } run(150000); OK(on9()&&cx()->fast.pd.polling,"line %d: %s, polling %d",k,cx()->fast.why,cx()->fast.pd.polling); OK(Q.hard<=1&&!offline,"line %d: %d resets, %d offline",k,Q.hard,offline); Q.chatty=true; run(600000); OK(on9()&&Q.hard<=1&&Q.nogoodcrc==0,"line %d chatty: %d resets, %d lost",k,Q.hard,Q.nogoodcrc); nlog=0; fast=false; run(4000); normal("line"); OK(W[3]->at<0,"still polling"); OK(!pulled_up,"pull-up left on"); OK(!offline&&Q.hard<=1,"line off"); sane("line"); }
	{ pdboot(PDC); line_stuck=true; run(40000); int o=ops; run(60000); printf("%d operations a minute at 9 V; ",ops-o); pdboot(PDC); run(40000); o=ops; run(60000); printf("%d with a working line\n",ops-o); }
	for(int t=9000;t<16000;t+=37){ pdboot(PDC); run(t); line_stuck=true; run(60000); OK(on9(),"line dies at %d: %s",t,cx()->fast.why); OK(Q.hard<=1&&!offline,"line dies at %d: %d resets",t,Q.hard); cx_remove(&CL); normal("line dies"); }
	for(int t=53;t<6000;t+=97)for(int h=0;h<2;h++){ pdboot(PDC); line_stuck=true; Q.half=h; Q.drop9_ms=t; run(40000+t%50); OK(Q.hard<=1&&!offline,"offer changed, line dead: %d resets",Q.hard); normal("line, offer"); }
	pdboot(PDC); run(150000); B.temp=180; B.board=170; run(3000); OK(on9(),"cold but possible"); B.cool=450; run(3000); normal("board much colder than the processor");
	pdboot(PDC); fast_s=60; run(150000); normal("time"); fast_s=0; OK(!cx_suspend(&CL.dev),"sleep"); irqoff=true; run(1); T+=60000; irqoff=false; cx_resume(&CL.dev); run(60000); OK(on9(),"wake counts as a new plug");
	T_("a rise is met early"); pdboot(PDC); run(150000); while(B.board<408){ B.board+=1; B.soc=450; run(10000); } OK(on9()&&cx()->fast.avg<41000&&cx()->fast.set<=950,"rise: %d at %d",cx()->fast.set,cx()->fast.avg);
	T_("daily life"); 
	pdboot(PDC); H.src=NONE; run(30000); irqoff=false; OK(!cx_suspend(&CL.dev),"sleep"); H.src=PDC; irqoff=true; run(1); T+=3600000; run(1); irqoff=false; cx_resume(&CL.dev); run(60000); OK(on9(),"plugged in while asleep: %s",cx()->fast.why);
	OK(!cx_suspend(&CL.dev),"sleep at 9 V"); normal("asleep"); irqoff=true; H.src=NONE; run(200); H.src=PC_PD; run(1); T+=60000; run(300); irqoff=false; Q.hard=Q.soft=0; Q.got9=0; cx_resume(&CL.dev); run(120000); OK(!Q.hard&&!Q.soft&&!Q.got9&&!on9(),"moved to a computer while asleep");
	pdboot(PDC); for(int i=0;i<40;i++){ H.src=PDC; run(2000+i*900); H.src=NONE; run(1500+i*200); } H.src=PDC; run(3700000); OK(on9()&&!cx()->fast.tripped,"after 40 quick plugs: %s",cx()->fast.why); sane("plugs"); fast=false; run(5000); normal("plugs");
}
static void unplug_tests(void){
	T_("unplugged at 9 V, as on 2026-12-28 at 17:29"); int worst=0;
	for(int g=0;g<2;g++)for(int s=0;s<150000;s+=s<3000?100:s<20000?1700:9000){ pdboot(PDC); for(int q=0;q<6000&&!cx()->fast.on;q++)run(10); if(!cx()->fast.on){ printf("FAIL: never at 9 V\n1 checks, 1 failed\n"); exit(1); } run(s); H.src=NONE; long long u=T; while(T-u<60000&&(cx()->fast.on||cx()->fast.active||cx()->online)){ run(10); if(g) H.r[0x11]|=0x80; }
		worst=max(worst,(int)(T-u)); OK(T-u<=2000,"%d ms after 9 V: not over after %lld ms",s,T-u); gd_latched=g; run(3000); normal("unplug at 9 V"); OK(!cx()->fast.tripped&&!cx()->fast.tried,"blocked by an unplug"); OK(offline==1,"offline %d",offline); H.src=PDC; run(25000); OK(on9(),"next plug, %d ms: %s",s,cx()->fast.why); gd_latched=false; sane("unplug at 9 V"); }
	printf("  over after %d ms at most\n",worst);
	T_("pulled at any step, back after 50 ms to 3 minutes: same charger, others, a computer"); int gaps[]={50,120,200,500,1000,2000,5000,180000}; enum src to[]={PDC,PLAIN5,PC_PD,PC,NONE,APPLE}; int slowest=0, n=0;
	for(int t=9000;t<16000;t+=t<13000?90:700)for(int g=0;g<8;g++)for(int k=0;k<6;k++){ if(k&&(t/90+g)%3) continue; pdboot(PDC); run(t); H.src=NONE; run(gaps[g]); if(to[k]==PC||to[k]==PC_PD){Q.got9=0;} H.src=to[k]; Q.hard=Q.soft=0; long long u=T; n++;
		if(k==0){ while(T-u<60000&&!on9()) run(100); OK(on9(),"same charger, pulled at %d for %d: %s",t,gaps[g],cx()->fast.why); slowest=max(slowest,(int)(T-u)); fast=false; run(5000); normal("replug"); OK((H.r[0]&63)>=0x24,"left slow: %02x, pulled at %d for %d",H.r[0],t,gaps[g]); }
		else { run(60000); normal("other plug"); OK(!on9()&&!cx()->fast.tripped,"other plug"); if(k==1||k==5) OK((H.r[0]&63)>=0x24,"plain charger left slow: %02x, pulled at %d for %d",H.r[0],t,gaps[g]); else OK((H.r[0]&63)<=8||k==4,"computer: %02x, pulled at %d for %d",H.r[0],t,gaps[g]); if(k==3||k==2) OK(!Q.hard&&!Q.got9&&!ever_dp_on_pc,"computer asked"); 
			H.src=NONE; run(2000); H.src=PDC; run(60000); OK(on9(),"charger after %d, pulled at %d for %d: %s",k,t,gaps[g],cx()->fast.why); }
		OK((H.r[7]&0x30)==0x10||cx()->fast.no_watchdog,"watchdog"); sane("replug"); }
	printf("  %d cases, 9 V again after %d ms at most\n",n,slowest);
	T_("five unplugs soon after 9 V, then the next plug");  pdboot(PDC); for(int i=0;i<5;i++){ run(30000); OK(on9(),"plug %d: %s",i,cx()->fast.why); H.src=NONE; run(3000); normal("series"); H.src=PDC; } run(30000); OK(on9(),"sixth: %s",cx()->fast.why);
	T_("sleep at 9 V and in every step, pulled just before, while asleep, on waking; restart and shutdown after a pull");
	for(int t=9000;t<16000;t+=130)for(int k=0;k<5;k++){ pdboot(PDC); run(t); if(k<2){ H.src=NONE; run(k?300:3); } OK(!cx_suspend(&CL.dev),"sleep refused, %d %d",t,k); normal("asleep"); irqoff=true; run(500); if(k==2) H.src=NONE; run(2000); if(k==3){ H.src=NONE; run(300); H.src=PLAIN5; } run(2000); irqoff=false; cx_resume(&CL.dev); if(k==4){ H.src=NONE; run(100); } run(5000); if(k==3) OK((H.r[0]&63)>=0x24,"slow after waking"); if(k!=3) H.src=NONE; run(1000); H.src=NONE; run(3000); OK(!cx()->online,"still online"); H.src=PDC; run(30000); OK(on9(),"after waking, %d %d: %s",t,k,cx()->fast.why); }
	for(int t=9000;t<16000;t+=70)for(int w=0;w<900;w+=w<20?5:290){ pdboot(PDC); run(t); H.src=NONE; run(w); long long u=T; cx_remove(&CL); normal("unload after a pull"); OK(T-u<1500,"unload takes %lld ms",T-u); OK((H.r[7]&0x30)==0x10&&(H.r[3]&0x10),"unload: watchdog %02x",H.r[7]); }
	T_("power at the plug fails for a moment at 9 V, the charger keeps its 9 V");
	for(int g=60;g<290;g+=20){ pdboot(PDC); run(40000); H.off_until=T+g; fast=false; long long u=T; while(T-u<15000&&cx()->fast.on) run(20); run(4000); OK(H.vbus<=5600,"left at 9 V after a gap of %d ms",g); normal("short gap at 9 V"); }
	T_("a computer at the plug right after 9 V, at any moment");
	for(int t=0;t<1000;t+=130)for(int g=20;g<900;g+=20){ pdboot(PDC); run(40000+t); H.src=NONE; run(g); H.src=PC; int bad=0; for(int i=0;i<600;i++){ run(10); if((H.r[0xb]>>5)==1&&(H.r[0xb]&4)&&(H.r[0]&63)>8) bad++; } OK(bad<=2,"computer asked for %02x for %d0 ms, gap %d",H.r[0]&63,bad,g); OK((H.r[0]&63)<=8,"computer: %02x",H.r[0]&63); }
	T_("swapped for a computer or another charger while the old one is slow to go back to 5 V");
	for(int k=0;k<2;k++)for(int s=100;s<6000;s+=140){ pdboot(PDC); run(40000); OK(on9(),"no 9 V"); Q.ignore5=true; Q.ignorehr=s%280==100; fast_s=1; run(s); H.src=NONE; run(150); H.src=k?PLAIN5:PC; Q.ignore5=Q.ignorehr=false; int bad=0; for(int i=0;i<900;i++){ run(10); if((H.r[0xb]>>5)==1&&(H.r[0xb]&4)&&(H.r[0]&63)>8) bad++; } fast_s=0;
		if(!k) OK(bad<=2&&(H.r[0]&63)<=8,"computer asked for %02x, %d0 ms, swapped at %d",H.r[0]&63,bad,s); else OK((H.r[0]&63)>=0x24,"other charger left at %02x, swapped at %d: %s",H.r[0]&63,s,cx()->fast.why); }
	T_("plugged in again while no new attempt is allowed: the watchdog runs out later");
	{ enum src to[]={PDC,PLAIN5,PC,APPLE}; for(int k=0;k<4;k++)for(int g=100;g<45000;g=g*3/2){ pdboot(PDC); run(40000); H.src=NONE; fast=false; run(g); H.src=to[k]; run(100000); if(k==2) OK((H.r[0]&63)<=8,"computer: %02x",H.r[0]&63); else OK((H.r[0]&63)>=0x24,"charger %d left at %02x after %d ms",k,H.r[0]&63,g); H.src=NONE; run(15000); OK((H.r[7]&0x30)==0x10,"watchdog %02x",H.r[7]); } }
	T_("a charger that only reacts to a cut CC line is not asked again at once"); pdboot(PDC); Q.ignore5=Q.ignorehr=true; run(40000); fast_s=1; run(20000); fast_s=0; OK(!cx()->fast.on,"still on"); run(120000); OK(!cx()->fast.on,"asked again");
	T_("a bad plug: power and CC gone every 25 s"); pdboot(PDC); { int n=0; for(int i=0;i<20;i++){ run(24500); n+=on9(); H.src=NONE; run(500); H.src=PDC; } OK(n>=5&&n<=7,"%d times 9 V",n); OK(cx()->fast.blocked>T/1000,"not blocked"); run(3700000); OK(on9(),"never again: %s",cx()->fast.why); }
	T_("unload while the charger refuses to go back"); pdboot(PDC); run(40000); Q.ignore5=Q.ignorehr=true; stuck9=true; fast=false; run(20000); OK(cx()->fast.dirty,"dirty"); cx_remove(&CL); OK((H.r[2]&0x18)==0x18&&H.r[4]==0x20&&!(H.r[0xd]&0x80)&&(H.r[0]&63)==8&&(H.r[0xf]&0x80),"left behind: 02=%02x 04=%02x 0d=%02x 00=%02x",H.r[2],H.r[4],H.r[0xd],H.r[0]); stuck9=false;
	T_("leftovers of a crash at 9 V: the driver finds 5 V but its own settings"); pdboot(PDC); H.r[0]=8; H.r[2]=1; H.r[4]=46; H.r[0xd]=0x80|57; H.r[0xf]&=0x7f; H.r[7]&=~0x30; H.wd_at=0; run(30000); OK(on9(),"%s",cx()->fast.why); OK(cx()->fast.old_vindpm==18,"old_vindpm"); fast=false; run(5000); normal("crash leftovers"); OK(!(H.r[0xd]&0x80)&&(H.r[0]&63)>=0x24,"0d=%02x 00=%02x",H.r[0xd],H.r[0]);
}
static void pd_tests(void){
	T_("PD: good 90 W charger, both sides of the plug, any pull-up");
	for(int k=0;k<6;k++){ pdboot(PDC);Q.flip=k&1;Q.rp=1+k/2;run(150000); OK(on9()&&max_iin9==1650&&max_ichg==2944,"iin %d ichg %d",max_iin9,max_ichg); OK(!offline&&Q.hard==1,"%d offline, %d resets",offline,Q.hard); sane("good"); OK(cx()->fast.type==6,"type %d",cx()->fast.type); OK(!cx()->fast.pd.polling&&pulled_up,"the line does not work"); }
	int l=nlog; run(3600000); OK(on9()&&!wd_resets&&nlog==l&&Q.hard==1,"not held"); fast=false;run(3000);normal("PD off");OK(!offline&&Q.hard==1,"way back: %d offline %d resets",offline,Q.hard); OK((H.r[0]&63)==0x25,"iin %02x",H.r[0]); fast=true;run(400000);OK(on9()&&Q.hard==1&&!offline,"second time, %d resets",Q.hard); B.temp=460;run(3000);normal("PD hot"); B.temp=250; sane("again");
	pdboot(PDC);run(40000);B.board=480;run(3000);normal("PD board");
	T_("PD: only looking"); pdboot(PDC);fast_look=true;l=nlog;run(200000);OK(!ever9&&!Q.got9&&!offline&&Q.hard==1&&Q.maxobj==1,"look");normal("look");OK((H.r[0]&63)==0x25,"look iin");printf("  lines %d\n",nlog-l);
	T_("PD: chargers without it"); pdboot(PDC);Q.talks=false;run(200000);OK(!ever9&&!offline,"no PD");normal("no PD"); enum src o[]={QC,PLAIN5,APPLE,PC,PC_ASLEEP}; for(int i=0;i<5;i++){pdboot(o[i]);run(200000);OK(!ever9&&!offline&&!ever_dp_on_pc,"src %d",i);normal("no CC");}
	T_("PD: other offers"); 
	pdboot(PDC);Q.n=1;run(100000);OK(!Q.got9&&Q.maxobj==1,"5 V only");normal("5 V only"); pdboot(PDC);Q.offer[1]=Q.offer[2];Q.offer[2]=Q.offer[3];Q.n=3;run(100000);OK(!Q.got9&&Q.maxobj==1,"no 9 V");normal("no 9 V");
	pdboot(PDC);Q.offer[1]=FX(9000,1000);run(100000);OK(!Q.got9,"9 V 1 A");normal("9 V 1 A"); pdboot(PDC);Q.offer[1]=FX(9000,1500);run(150000);OK(on9()&&max_iin9==1500,"9 V 1.5 A: %d",max_iin9); pdboot(PDC);Q.offer[0]=FX(5000,1500);Q.offer[1]=FX(9000,1000);run(100000);normal("5 V 1.5 A");OK(100+50*(H.r[0]&63)<=1500,"5 V 1.5 A: %02x",H.r[0]);
	pdboot(PDC);Q.offer[0]=FX(9000,3000);run(100000);OK(!Q.maxobj&&!ever9,"first offer is not 5 V");normal("first");
	T_("PD: difficult chargers");
	pdboot(PDC);Q.refuse=true;run(300000);OK(!ever9,"refuse");normal("refuse");sane("refuse"); pdboot(PDC);Q.mute=true;run(300000);OK(!ever9,"mute");normal("mute");
	pdboot(PDC);Q.never_ready=true;run(300000);OK(!ever9,"never ready");normal("never ready"); pdboot(PDC);Q.accept_ms=25;Q.trans_ms=500;run(40000);OK(on9(),"slow charger");
	pdboot(PDC);Q.ignore5=true;run(40000);OK(on9(),"i5");fast=false;run(8000);normal("ignores 5 V");OK(!offline&&Q.hard==2,"i5 off %d %d",offline,Q.hard);
	pdboot(PDC);Q.ignore5=true;run(40000);Q.ignorehr=true;fast=false;run(9000);normal("ignores reset");OK(!offline,"ihr offline");
	pdboot(PDC);Q.twelve=true;run(100000);normal("12 V");OK(cx()->fast.tripped&&hi_ms<=400&&!cx()->fast.on,"12 V: %d",max_iin9);
	for(int k=1;k<700;k+=50){pdboot(PDC);Q.chatty=true;run(12000+k);fast=k%2;run(100000);OK(on9()&&Q.swaps>5,"chatty");sane("chatty");}
	pdboot(PDC);Q.selfreset_ms=5000;run(3600000);printf("  a charger that resets itself 5 s after 9 V: %d resets, %d offline events in an hour\n",Q.hard,offline);OK(cx()->fast.blocked>T/1000&&offline<=3,"reset loop");normal("reset loop");
	for(int t=53;t<9000;t+=333)for(int h=0;h<2;h++){pdboot(PDC);Q.drop9_ms=t;Q.half=h;run(60000);normal("offer withdrawn");OK(Q.hard<=1&&!offline,"withdrawn %d: %d resets",t,Q.hard);sane("withdrawn");}
	pdboot(PC_PD);{u8 a[256];memcpy(a,P.r,256);run(600000);OK(!memcmp(a,P.r,256)&&!Q.hard&&!Q.soft,"computer with PD touched");}
	for(int t=9000;t<12000;t+=100){pdboot(PDC);host_at=T+t;run(60000);OK(!Q.got9,"a computer talks at %d",t);normal("host");}
	T_("PD: a slow tablet"); for(int t=0;t<8000;t+=200){pdboot(PDC);slow_until=T+10000+t;run(60000);OK(on9()||clean(),"slow");fast=false;run(9000);normal("slow, off");sane("slow");OK(offline<=1,"slow offline %d",offline);}
	T_("PD: cable pulled at any moment, then a computer, or moved to one"); int late=0;
	for(int t=9000;t<26000;t+=50){pdboot(PDC);long long u=T+t;unplug_at=u;run(t+6000);normal("PD unplug");OK(offline==1,"pulled at %d: %d offline events",t,offline);late=max(late,(int)(off_at-u));sane("unplug");H.src=PC_PD;Q.hard=Q.soft=0;run(60000);OK(!Q.hard&&!Q.soft&&(H.r[0]&63)==8,"PC after PD at %d: %02x",t,H.r[0]);}
	printf("  a pulled cable is reported after %d ms at most\n",late);
	for(int t=9000;t<20000;t+=70)for(int g=60;g<1300;g+=240){pdboot(PDC);unplug_at=T+t;back_at=unplug_at+g;trig_src=PC_PD;run(60000);OK(clean()&&(H.r[0]&63)<=8,"moved at %d+%d: %02x",t,g,H.r[0]);sane("moved");}
	T_("PD: Linux stops at any moment, then a restart");
	for(int t=9000;t<26000;t+=100){pdboot(PDC);long long e=T+t;while(T<e)run(1);H.crashed=true;run(45000);OK((H.vbus<5600||max_vbus==9100)&&(H.r[4]&0x7f)<=32&&(H.vbus<6000||(H.r[0]&63)<=8),"crash at %d: vbus %d iin %02x",t,H.vbus,H.r[0]);
		H.crashed=false;P.irq_on=false;P.in=false;nw=0;pd_clients=0;held=0;cx_probe(&CL);fast_qc=false;run(500000);OK(on9(),"after a crash at %d: vbus %d, %s",t,H.vbus,cx()->fast.why);sane("crash");}
	T_("PD: sleep, unload at any moment");
	for(int t=9000;t<26000;t+=130){pdboot(PDC);run(t);int q=cx_suspend(&CL.dev);OK(!q,"suspend");normal("PD suspend");OK(!offline,"suspend offline");sane("suspend");long long z=T;irqoff=true;run(1);irqoff=false;cx_resume(&CL.dev);run(400000);OK(on9(),"after wake"); pdboot(PDC);run(t);cx_remove(&CL);normal("PD remove");OK(!offline,"remove offline");}
	T_("PD: I2C errors at every single operation");
	pdboot(PDC);run(24000);int total=ops,n=0; int bursts[]={1,5,40,1<<30}; for(int b=0;b<4;b++)for(int i=0;i<total+20;i++){pdboot(PDC);fail_from=i+30;fail_n=bursts[b];run(30000);if(b<3){fail_from=-1;run(9000);fast=false;run(30000);normal("PD i2c");}else{run(90000);OK((H.vbus<6000||(H.r[0]&63)<=8)&&(H.r[4]&0x7f)<=32,"i2c dead from %d",i);fail_from=-1;run(40000);OK(clean()||on9(),"i2c back from %d",i);}sane("i2c");n++;} printf("  %d error runs\n",n);
}
static bool pc_said(void){ return !strcmp(cx()->fast.why,"a computer is connected")||!strcmp(cx()->fast.why,"USB port could not be detached")||!strcmp(cx()->fast.why,"not a wall charger"); }
static void asleep(int ms,enum src to){ OK(!cx_suspend(&CL.dev),"sleep refused"); irqoff=true; H.pullup=false; G.state=0; int e=T+ms/2; while(T<e) step(1); H.src=NONE; step(400); H.src=to; step(ms/2); H.pullup=true; cx_resume(&CL.dev); irqoff=false; }
static void host_tests(void){
	T_("computer first, then a wall charger (2026-12-30): the old speed is left over");
	for(int k=0;k<2;k++)for(int on=300;on<40000;on=on*3+70)for(int g=700;g<20000;g=g*3){ boot(PC); fast_qc=k; run(on); OK(!on9()&&!Q.got9&&!asked_any,"9 V at a computer"); H.src=NONE; run(g); if(on>1000) OK(!G.state&&G.speed==3,"model: state %d speed %d",G.state,G.speed);
		H.src=k?QC:PDC; run(40000); OK(on9(),"no 9 V after a computer for %d ms, %d ms off, qc %d: %s",on,g,k,cx()->fast.why); }
	T_("driver loaded with the old speed already there"); boot(NONE); run(1000); cx_remove(&CL); G.speed=3; nw=0; chg=NULL; if(cx_probe(&CL)) OK(0,"probe"); fast_qc=false; run(2000); H.src=PDC; run(40000); OK(on9(),"%s",cx()->fast.why);
	T_("wall charger, then a computer, and back");
	for(int s=0;s<2;s++)for(int a=100;a<9000;a+=1700)for(int g=30;g<9000;g=g*2+5){ pdboot(PDC); if(s) G.speed=3; addr_ms=a; if(s) cx_gadget_forget(cx()); run(40000); OK(on9(),"start: %s",cx()->fast.why); H.src=NONE; run(g); Q.got9=0; H.src=PC; run(40000);
		OK(!on9()&&!Q.got9&&!ever_dp_on_pc&&!asked_pc,"9 V asked of a computer"); OK((H.r[0]&63)<=8,"computer: %02x",H.r[0]&63); OK(pc_said(),"computer not recognised: %s",cx()->fast.why); H.src=NONE; run(2000); H.src=PDC; run(40000); OK(on9(),"back at the charger: %s",cx()->fast.why); }
	T_("computer connects while the state is still updating; the chip takes it for a wall charger");
	for(int k=0;k<2;k++)for(int s=0;s<2;s++)for(int t=1000;t<20000;t+=t<9000?1000:60)for(int a=100;a<6000;a+=2900){ boot(k?QC:PDC); fast_qc=k; if(s){ G.speed=3; cx_gadget_forget(cx()); } addr_ms=a; host_at=T+t; bool q=false,seen=false; int late=0;
		for(int i=0;i<2500;i++){ bool h=host_ms>=(s?150:160); bool b=k?asked_any:Q.got9; run(10); bool n=k?asked_any:Q.got9; if(h&&!b&&n) late++; }
		OK(!late,"asked for 9 V after the computer was known: qc %d, old speed %d, at %d, address after %d",k,s,t,a); if(t<9000) OK(!on9()&&!Q.got9&&!asked_any,"9 V, at %d",t); }
	T_("plugged in after deep sleep, or changed while asleep; with and without an old speed");
	for(int s=0;s<2;s++)for(int k=0;k<5;k++)for(int z=1000;z<200000;z*=7){ enum src a[]={NONE,PC,PDC,NONE,PC},b[]={PDC,PDC,PC,PC,PC}; pdboot(NONE); run(1000); H.src=a[k]; if(s){ G.speed=3; cx_gadget_forget(cx()); } run(20000); Q.got9=0; asleep(z,b[k]); run(40000);
		if(b[k]==PDC) OK(on9(),"case %d, old speed %d, sleep %d: %s",k,s,z,cx()->fast.why); else OK(!on9()&&!Q.got9&&pc_said(),"computer, case %d: %s",k,cx()->fast.why); 
		H.src=NONE; run(2000); asleep(z,NONE); run(1000); H.src=PDC; run(40000); OK(on9(),"plug after sleep, case %d: %s",k,cx()->fast.why); }
}
int main(int c,char**v){ quiet=c<2; if(getenv("HOST")){ host_tests(); printf("%d checks, %d failed\n",checks,fails); return 0; } host_tests(); unplug_tests(); if(getenv("ONLY")){printf("%d checks, %d failed\n",checks,fails);return 0;} heat_tests(); pd_tests();
	T_("good charger: up to 1700 mA and Samsung's battery current, screen on and off");
	boot(QC); fast=false; run(60000); OK(!ever9&&H.r[0x15]==0&&nlog<3,"fast=0 does something"); int o=ops; run(60000); printf("  I2C operations per minute with fast=0: %d\n",ops-o); fast=true; run(150000);
	OK(on9(),"no 9 V"); OK(max_iin9==1700&&max_ichg==2944,"iin %d ichg %d",max_iin9,max_ichg); OK((H.r[7]&0x30)==0x10,"watchdog"); OK(H.r[0xd]==(0x80|57),"vindpm");
	run(3600000); OK(on9()&&wd_resets==0&&max_iin9==1700&&max_ichg==2944,"not held for an hour"); int l=nlog; printf("  log lines in all: %d\n",l);
	{ int bt[][3]={{330,1000,1000},{410,1000,1000},{425,500,1000},{440,0,660},{455,0,150},{465,0,0}};
	for(int i=0;i<6;i++)for(int s=0;s<2;s++){ B.board=bt[i][0];B.screen=!s;run(600000); int w=bt[i][1+s]; OK(on9()&&abs(cx()->fast.set-w)<=65,"board %d screen %d: level %d",bt[i][0],!s,cx()->fast.set); OK(100+50*(H.r[0]&63)>=1150&&(H.r[4]&0x7f)>=32,"slower than at 5 V"); } B.screen=true; }
	B.board=330; run(600000); OK(H.r[4]==46,"board back"); B.board=480;run(3000);normal("board 48");run(400000);OK(!ever9||clean(),"hot restart");
	B.board=330; run(400000); OK(on9(),"later again after board"); fast=false; run(3000); normal("fast=0"); OK((H.r[0]&63)==0x25,"iin after: %02x",H.r[0]); run(60000); OK((H.r[0]&63)==0x25,"iin after watchdog %02x",H.r[0]); 
	unplug_at=T+1; run(20000); OK((H.r[7]&0x30)==0x10,"watchdog setting not back after unplug"); 
	T_("trial time ends by itself, no second attempt"); boot(QC); fast_s=120; run(160000); normal("time"); ever9=false; run(900000); OK(!ever9,"again"); H.src=NONE; run(5000); H.src=QC; run(40000); OK(on9(),"new plug");
	T_("no power good during the detection, 50 ms to 5 s");
	for(int g=50;g<=5000;g+=50){boot(QC);gap=g;run(20000); if(g<=1900) OK(on9()&&!offline,"gap %d: %d offline events",g,offline); else if(g>=2100) OK(!ever9&&offline<=1,"gap %d beyond the bound, %d",g,offline); run(20000); if(g>=2100) {normal("long gap");OK((H.r[0]&63)==0x2e||(H.r[0]&63)==0x3f,"gap %d limit %02x",g,H.r[0]);} }
	T_("cable pulled or moved to a computer inside the detection gap");
	for(int g=100;g<=3000;g+=290)for(int t=0;t<g+400;t+=50)for(int w=0;w<1400;w+=200){ boot(QC);gap=g;trig=1;trig_ms=t;trig_back=w;trig_src=w?PC_ASLEEP:NONE;run(60000);
		OK(!trig,"attempt did not get there"); OK(!ever_dp_on_pc&&!ever9,"moved at %d of %d, %d ms: handshake on a computer",t,g,w); OK(offline<=1+(g>=2000),"%d offline events",offline);
		if(!w) OK(offline>=1&&off_at-pulled<=2600,"pulled at %d of %d: told after %lld ms",t,g,off_at-pulled); else OK((H.r[0]&63)<=8,"moved at %d of %d: limit %02x",t,g,H.r[0]);
		normal("detection, plug"); }
	boot(QC);gap=2600;run(3600000);printf("  power events in an hour with a gap that is always too long: %d\n",offline);OK(offline<=3,"loop %d",offline);
	T_("the same during the greeting and the request");
	for(int k=2;k<4;k++)for(int t=0;t<2400;t+=50)for(int w=0;w<1400;w+=100){ boot(QC);trig=k;trig_ms=t;trig_back=w;trig_src=w?PC_ASLEEP:NONE;run(60000);
		if(k==2&&t<1900) OK(!asked_pc&&!ever9,"moved %d ms into the greeting, %d ms: a computer was asked for 9 V",t,w); OK(asked_pc<=600,"9 V level at a computer for %d ms",asked_pc);
		OK(clean(),"plug, step %d",k); OK(offline<=1,"events"); if(!w) OK(offline==1&&off_at-pulled<=1500,"step %d, pulled at %d: told after %lld ms",k,t,off_at-pulled); else OK((H.r[0]&63)<=8,"step %d +%d %d: limit %02x",k,t,w,H.r[0]); }
	T_("short loss of power by the charger itself");
	for(int m=20;m<=1000;m+=20){ boot(QC);blink=m;run(20000);if(m<=100)OK(on9()&&!offline&&hi_ms<=400&&max_ichg<=2944,"blink %d, %d ms",m,hi_ms);if(m>=460)OK(!on9()&&clean(),"blink %d is too long",m);OK(offline<=1,"blink events"); }
	for(int m=20;m<=1000;m+=20){ boot(QC);trig=2;trig_ms=700;trig_back=m;trig_src=QC;run(20000);if(m>100)OK(!ever9&&!asked_any&&clean(),"gap in the greeting %d",m); }
	printf("  chip's own input limit at 9 V after a blink: %d ms at most\n",hi_max);
	T_("each attempt writes few lines"); boot(QC);gap=700;fast=false;run(20000);nlog=0;fast=true;run(15000);OK(nlog<=5,"%d lines",nlog);
	T_("plain 5 V, computer, sleeping computer, Apple-type");
	boot(PLAIN5); run(600000); OK(max_vbus<5600,"5V"); normal("plain"); OK((H.r[0]&63)==0x25,"plain iin");
	enum src pcs[]={PC,PC_ASLEEP}; for(int i=0;i<2;i++){ boot(pcs[i]); u8 a[0x16]; run(5000); memcpy(a,H.r,0x16); run(600000); a[0xc]=H.r[0xc]; OK(!ever_dp_on_pc&&!memcmp(a,H.r,0x16)&&H.pullup,"computer touched"); }
	boot(PC_ASLEEP); H.r[0xb]=(H.r[0xb]&0x1f)|0xc0; run(600000); OK(!ever_dp_on_pc,"PC taken for non-standard by the chip"); OK(clean()&&(H.r[0]&63)==8,"PC limit %02x",H.r[0]);
	boot(PC); H.r[0xb]=(H.r[0xb]&0x1f)|0xc0; run(600000); OK(!ever_dp_on_pc&&H.pullup,"PC with host, wrong type"); 
	boot(APPLE); run(600000); OK(max_vbus<5600&&(H.r[0]&63)==0x25,"apple"); normal("apple");
	T_("charger that switches off, wrong voltages, unsteady, weak, sagging");
	boot(REFUSE_OFF); run(3600000); printf("  power losses caused in an hour: %d\n",offline); OK(offline<=3,"refuse loops %d",offline); normal("refuse");
	boot(TWELVE); run(60000); OK(H.ocp&&cx()->fast.iin==0&&max_vbus<=12000,"12 V"); normal("12 V"); 
	boot(SEVEN); run(100000); normal("7 V"); boot(WOBBLE); run(100000); normal("wobble"); OK(max_iin9<=500,"wobble current");
	boot(WEAK); run(150000); OK(on9()&&100+50*(H.r[0]&63)<=1200&&max_iin9<=1250,"weak: %d",100+50*(H.r[0]&63)); boot(QC);run(40000);over=1;run(3000);over=0;run(2000);normal("10 V");OK(cx()->fast.tripped,"10 V does not block"); boot(SAG); run(100000); normal("sag");
	boot(QC);run(40000);stuck=1;fast=false;run(20000);OK(cx()->fast.dirty&&(H.r[0]&63)==8&&!(H.r[0xf]&0x80)&&(H.r[0x10]&0x80),"charger stays at 9 V: %02x",H.r[0]);stuck=0;run(30000);normal("stayed at 9 V");
	T_("battery and sensors");
	struct{int t0,t1;}bb[]={{250,460},{250,110},{250,530},{250,0}}; for(int i=0;i<4;i++){boot(QC);B.temp=bb[i].t0;run(40000);OK(on9(),"t");B.temp=bb[i].t1;run(3000);normal("temp");ever9=false;run(600000);OK(!ever9,"temp again"); if(i>1)OK(!(H.r[3]&0x10)&&!(H.r[7]&0x30),"guard did not stop"); B.temp=250; run(400000); OK(on9(),"after temp");}
	for(int t=-100;t<600;t+=5){boot(QC);B.temp=t;run(40000);OK(ever9==(t>=150&&t<400),"start at %d",t);} 
	boot(QC);run(40000);test_temp=530;run(12000);normal("test_temp"); OK(!(H.r[3]&0x10),"guard");
	boot(QC);B.gone=true;run(100000);OK(!ever9,"no gauge"); boot(QC);run(40000);B.gone=true;run(1500);OK((H.r[4]&0x7f)*64<=1000,"gauge lost: current");run(6000);normal("gauge lost");run(70000);OK(!(H.r[3]&0x10),"guard after gauge lost");
	boot(QC);run(40000);B.frozen=true;run(130000);normal("frozen"); boot(QC);run(40000);B.board_gone=true;run(3000);normal("board gone"); boot(QC);B.board_gone=true;run(60000);OK(!ever9,"board missing");
	boot(QC);run(40000);B.uv=4260000;run(3000);normal("vbat high");OK(cx()->fast.tripped,"trip");
	T_("the chip: faults, heat, measuring, lost settings");
	int fl[]={0x80,0x10,0x20,0x30,0x08}; for(int i=0;i<5;i++){boot(QC);run(40000);H.r[0xc]|=fl[i];run(3000);normal("fault");} boot(QC);run(40000);H.r[0xc]|=5;run(3000);OK(on9(),"ntc");
	boot(QC);run(40000);run(120000);therm=1;run(1500);OK((H.r[4]&0x7f)*64<2500,"therm down");run(15000);normal("therm"); boot(QC);run(160000);therm=1;run(1200);therm=0;run(160000);OK(on9()&&(H.r[4]&0x7f)*64<2700,"heat: current came back up"); boot(QC);run(40000);adc_dead=1;run(45000);OK(H.vbus<5600&&!(H.r[0x15]&0xfc)&&(H.r[0]&63)<=8,"adc dead"); H.src=NONE;run(20000);H.vbus=5000;normal("adc dead, unplugged"); boot(QC);adc_dead=1;run(40000);OK(!ever9,"adc start"); boot(QC);adc_wrong=1;run(40000);OK(!ever9,"adc wrong");
	boot(QC);run(40000);defaults();run(3000);normal("lost settings");OK(cx()->fast.tripped||cx()->fast.tried,"trip2"); pdboot(PDC);run(40000);defaults();run(3000);normal("lost settings, PD");OK(cx()->fast.tripped,"trip3"); boot(QC); H.r[0xd]=0x12;
	T_("chip fallback: Linux stops at any moment (every 100 ms)");
	for(int t=9000;t<45000;t+=100){boot(QC);long long e=T+t;while(T<e)run(1);H.crashed=true;run(45000);OK(H.vbus<5600&&!(H.r[0x15]&0xfc)&&(H.r[4]&0x7f)<=32,"crash at %d: vbus %d",t,H.vbus);} 
	T_("cable pulled at any moment (every 50 ms), then a computer");
	for(int t=9000;t<30000;t+=50){boot(QC);unplug_at=T+t;run(t+4000);normal("unplug");ever_dp_on_pc=false;H.src=PC;run(60000);OK(!ever_dp_on_pc&&(H.r[0]&63)==8,"PC after unplug at %d: %02x",t,H.r[0]);}
	T_("cable moved to a computer within 100 ms to 1 s");
	for(int t=9000;t<30000;t+=170)for(int g=100;g<1100;g+=200){boot(QC);unplug_at=T+t;run(t+g);H.src=PC;run(20000);OK(H.vbus<5600&&(H.r[0]&63)<=8&&clean(),"quick move %d+%d: iin %02x",t,g,H.r[0]);}
	T_("sleep, unload at any moment");
	for(int t=9000;t<30000;t+=130){boot(QC);run(t);int r=cx_suspend(&CL.dev);OK(!r,"suspend");normal("suspend");long long z=T;irqoff=true;run(1);T=z+600000;irqoff=false;cx_resume(&CL.dev);run(400000);OK(on9(),"after wake"); boot(QC);run(t);cx_remove(&CL);normal("remove");OK((H.r[7]&0x30)==0x10,"wd");}
	T_("I2C errors: every single operation, bursts of 1, 5, 40 and for good");
	boot(QC);run(30000);int total=ops,n=0; int bursts[]={1,5,40,1<<30}; for(int b=0;b<4;b++)for(int i=0;i<total+20;i++){boot(QC);fail_from=i+30;fail_n=bursts[b];run(30000);if(b<3){fail_from=-1;run(5000);OK(cx()->fast.on||!cx()->fast.active||cx()->fast.dirty,"state");fast=false;run(25000);normal("i2c");}else{H.dead=false;run(90000);OK(H.vbus<5600&&!(H.r[0x15]&0xfc),"i2c dead from %d: vbus %d",i,H.vbus);fail_from=-1;run(30000);OK(clean()||on9(),"i2c back");}n++;}
	boot(QC);run(40000);fail_from=ops;fail_n=1<<30;OK(cx_suspend(&CL.dev)!=0,"sleep must be refused"); printf("  %d error runs\n",n);
	T_("leftover on the data lines at load"); boot(NONE);H.r[0x15]=0xa8;cx_probe(&CL);OK(!H.r[0x15],"leftover");
	printf("%d checks, %d failed\n",checks,fails); return !!fails; }
