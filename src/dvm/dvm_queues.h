/* Copyright © 2026 Yuichiro Nakada / Project Lunaria
 * SPDX-License-Identifier: MPL-2.0
 * ArrayBlockingQueue: fixed ring, reentrant exclusion and two FIFO conditions.
 * The interpreter lock protects native bookkeeping. Every wait releases it;
 * no guest stack is unwound and no polling deadline is invented.
 *
 * A waiter parks on its own address, and only one that can go on is woken: every
 * operation takes and releases the exclusion, so waking the whole queue on each
 * release made one thread polling isEmpty() keep all idle consumers running.
 */
struct abq_waiter { struct abq_waiter *next; bool signalled; };
struct abq_waiters { struct abq_waiter *first, *last; };
struct abq_state {
  uint32_t capacity, count, head, depth;
  dvm_ref owner;
  uint64_t serial;
  bool fair;
  dvm_ref items;
  struct abq_waiters locks, readers, writers;
  uint64_t ids[];
};
static void abq_append(struct abq_waiters *list, struct abq_waiter *w)
{
  w->next=NULL;
  if(list->last) list->last->next=w;
  else list->first=w;
  list->last=w;
}
static void abq_unlink(struct abq_waiters *list, struct abq_waiter *w)
{
  struct abq_waiter *prev=NULL;
  for(struct abq_waiter *p=list->first; p; prev=p,p=p->next) if(p==w) {
    if(prev) prev->next=p->next;
    else list->first=p->next;
    if(list->last==p) list->last=prev;
    p->next=NULL;
    return;
  }
}
static bool abq_interrupt(struct dvm *vm)
{
  if(!dvm__thread_take_interrupt(vm)) return false;
  dvm__throw(vm,"java/lang/InterruptedException","queue wait interrupted");
  return true;
}
static void abq_park(struct dvm *vm,const struct abq_waiter *w,uint64_t ns,bool timed)
{
  dvm_ref thread=dvm__current_thread(vm);
  dvm__thread_set_state(vm,thread,timed ? DVM_THREAD_TIMED_WAITING : DVM_THREAD_WAITING);
  dvm__thread_set_wait(vm,(uintptr_t)w);
  dvm_gil_wait_for_ns(vm,(uintptr_t)w,ns);
  dvm__thread_set_wait(vm,0);
  dvm__thread_set_state(vm,thread,DVM_THREAD_RUNNABLE);
}
/* Whoever is next in line for a free exclusion. */
static void abq_wake_next(const struct abq_state *q)
{
  if(!q->owner && q->locks.first) dvm_gil_notify_for((uintptr_t)q->locks.first);
}
static bool abq_lock(struct dvm *vm,struct abq_state *q,bool interruptible,
                     struct abq_waiter *transferred)
{
  struct abq_waiter local={0},*w=transferred ? transferred : &local;
  bool queued=transferred!=NULL;
  dvm_ref me=dvm__current_thread(vm);
  for(;;) {
    if(dvm_is_stopping(vm) || (interruptible && abq_interrupt(vm))) {
      if(queued) abq_unlink(&q->locks,w);
      abq_wake_next(q);
      return false;
    }
    if(q->owner==me || (!q->owner &&
       (!q->fair || !q->locks.first || q->locks.first==w))) {
      if(queued) abq_unlink(&q->locks,w);
      q->owner=me;
      ++q->depth;
      return true;
    }
    if(!queued) { abq_append(&q->locks,w); queued=true; }
    abq_park(vm,w,UINT64_MAX,false);
  }
}
static void abq_unlock(struct abq_state *q)
{
  if(--q->depth==0) { q->owner=0; abq_wake_next(q); }
}
/* The signalled waiter runs once the exclusion reaches it. */
static void abq_signal(struct abq_state *q,struct abq_waiters *condition)
{
  struct abq_waiter *w=condition->first;
  if(!w) return;
  abq_unlink(condition,w);
  w->signalled=true;
  abq_append(&q->locks,w);
}
static bool abq_await(struct dvm *vm,struct abq_state *q,
                      struct abq_waiters *condition,uint64_t ns,bool timed)
{
  struct abq_waiter w={0};
  if(abq_interrupt(vm)) return false;
  uint64_t began=luna_os_monotonic_ns();
  uint32_t depth=q->depth;
  abq_append(condition,&w);
  q->depth=1;
  abq_unlock(q);
  bool interrupted=false;
  while(!w.signalled && !dvm_is_stopping(vm)) {
    if(dvm__thread_take_interrupt(vm)) { interrupted=true; break; }
    uint64_t elapsed=luna_os_monotonic_ns()-began;
    if(timed && elapsed>=ns) break;
    abq_park(vm,&w,timed ? ns-elapsed : UINT64_MAX,timed);
  }
  if(!w.signalled) {
    abq_unlink(condition,&w);
    abq_append(&q->locks,&w);
  }
  if(!abq_lock(vm,q,false,&w)) return false;
  q->depth=depth;
  if(interrupted) {
    dvm__throw(vm,"java/lang/InterruptedException","queue wait interrupted");
    return false;
  }
  return true;
}
static struct abq_state *abq_of(struct dvm *vm,dvm_ref self)
{
  struct dvm_object *o=dvm__obj(vm,self);
  return o ? o->data : NULL;
}
static dvm_ref *abq_items(struct dvm *vm,struct abq_state *q)
{ return dvm_array_data(vm,q->items); }
static uint32_t abq_slot(const struct abq_state *q,uint32_t offset)
{
  uint32_t slot=q->head+offset; /* both operands are < capacity <= INT32_MAX */
  return slot>=q->capacity ? slot-q->capacity : slot;
}
static void abq_enqueue(struct dvm *vm,struct abq_state *q,dvm_ref value)
{
  uint32_t i=abq_slot(q,q->count++);
  dvm_keep_managed(vm,value);
  abq_items(vm,q)[i]=value;
  q->ids[i]=++q->serial;
  abq_signal(q,&q->readers);
}
static dvm_ref abq_remove_at(struct dvm *vm,struct abq_state *q,uint32_t offset)
{
  dvm_ref *items=abq_items(vm,q),value=items[abq_slot(q,offset)];
  if(!offset) {
    items[q->head]=0;
    q->ids[q->head]=0;
    q->head=abq_slot(q,1);
  } else {
    for(uint32_t j=offset; j+1<q->count; ++j) {
      uint32_t a=abq_slot(q,j),b=abq_slot(q,j+1);
      items[a]=items[b]; q->ids[a]=q->ids[b];
    }
    uint32_t last=abq_slot(q,q->count-1);
    items[last]=0; q->ids[last]=0;
  }
  --q->count;
  abq_signal(q,&q->writers);
  return value;
}
static bool abq_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  int32_t capacity=ARG(0).i;
  if(capacity<=0) { dvm__throw(vm,"java/lang/IllegalArgumentException","capacity <= 0"); return false; }
  if((size_t)capacity>(SIZE_MAX-sizeof(struct abq_state))/sizeof(uint64_t)) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","queue capacity"); return false;
  }
  struct abq_state *q=calloc(1,sizeof *q+(size_t)capacity*sizeof *q->ids);
  if(!q) { dvm__throw(vm,"java/lang/OutOfMemoryError","queue capacity"); return false; }
  q->capacity=(uint32_t)capacity;
  q->fair=nargs>1 && ARG(1).i;
  q->items=dvm_new_array(vm,'L',"Ljava/lang/Object;",q->capacity);
  if(!q->items) { free(q); dvm__throw(vm,"java/lang/OutOfMemoryError","queue items"); return false; }
  struct dvm_object *o=dvm__obj(vm,self);
  if(o->data_destroy) o->data_destroy(o->data); else free(o->data);
  o->data=q; o->data_destroy=free;
  (void)(dvm_set_field)(vm,self,"items","[Ljava/lang/Object;",(union dvm_value){.l=q->items});
  if(nargs==3) {
    if(!ARG(2).l) { dvm__throw(vm,"java/lang/NullPointerException","collection"); return false; }
    union dvm_value it={0},has={0},item={0};
    if(!am_vcall(vm,ARG(2).l,"iterator","()Ljava/util/Iterator;",NULL,0,&it)) return false;
    dvm_pin(vm,it.l);
    bool good=true;
    while(good) {
      good=am_vcall(vm,it.l,"hasNext","()Z",NULL,0,&has);
      if(!good || !has.i) break;
      good=am_vcall(vm,it.l,"next","()Ljava/lang/Object;",NULL,0,&item);
      if(!good) break;
      if(!item.l) { dvm__throw(vm,"java/lang/NullPointerException","collection element"); good=false; }
      else if(q->count==q->capacity) { dvm__throw(vm,"java/lang/IllegalArgumentException","collection exceeds capacity"); good=false; }
      else abq_enqueue(vm,q,item.l);
    }
    dvm_unpin(vm,it.l);
    if(!good) return false;
  }
  RETV();
}
static bool abq_transfer(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  const char *name=builtin_name(vm);
  bool insert=dvm_streq(name,"add") || dvm_streq(name,"offer") || dvm_streq(name,"put");
  bool timed=insert ? nargs==3 : nargs==2;
  bool blocking=timed || dvm_streq(name,"put") || dvm_streq(name,"take");
  if(insert && !ARG(0).l) { dvm__throw(vm,"java/lang/NullPointerException","element"); return false; }
  int64_t timeout=0;
  if(timed) {
    int offset=insert ? 1 : 0;
    if(!ARG(offset+1).l) { dvm__throw(vm,"java/lang/NullPointerException","unit"); return false; }
    timeout=tu_rescale(ARG(offset).j,tu_scale(vm,ARG(offset+1).l),1);
  }
  struct abq_state *q=abq_of(vm,self);
  if(!q || !abq_lock(vm,q,blocking,NULL)) return false;
  uint64_t began=luna_os_monotonic_ns();
  bool good=true;
  while(insert ? q->count==q->capacity : !q->count) {
    uint64_t elapsed=luna_os_monotonic_ns()-began;
    if(!blocking || (timed && (timeout<=0 || elapsed>=(uint64_t)timeout))) break;
    good=abq_await(vm,q,insert ? &q->writers : &q->readers,
                   timed ? (uint64_t)timeout-elapsed : UINT64_MAX,timed);
    if(!good) break;
  }
  if(good && (insert ? q->count<q->capacity : q->count>0)) {
    if(insert) { abq_enqueue(vm,q,ARG(0).l); out->i=1; }
    else out->l=abq_remove_at(vm,q,0);
  } else if(good) {
    out->u=0;
    if(dvm_streq(name,"add") || dvm_streq(name,"remove")) {
      dvm__throw(vm,insert ? "java/lang/IllegalStateException" : "java/util/NoSuchElementException","queue has no available element/space");
      good=false;
    }
  }
  if(q->owner==dvm__current_thread(vm)) abq_unlock(q);
  return good;
}
static bool abq_query(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args; (void)nargs;
  struct abq_state *q=abq_of(vm,self);
  if(!q || !abq_lock(vm,q,false,NULL)) return false;
  const char *name=builtin_name(vm);
  bool good=true;
  if(dvm_streq(name,"size")) out->i=(int32_t)q->count;
  else if(dvm_streq(name,"isEmpty")) out->i=!q->count;
  else if(dvm_streq(name,"remainingCapacity")) out->i=(int32_t)(q->capacity-q->count);
  else if(dvm_streq(name,"clear")) {
    memset(abq_items(vm,q),0,(size_t)q->capacity*sizeof(dvm_ref));
    memset(q->ids,0,(size_t)q->capacity*sizeof(uint64_t));
    q->head=q->count=0;
    while(q->writers.first) abq_signal(q,&q->writers);
  } else {
    out->l=q->count ? abq_items(vm,q)[q->head] : 0;
    if(!out->l && dvm_streq(name,"element")) { dvm__throw(vm,"java/util/NoSuchElementException","empty queue"); good=false; }
  }
  abq_unlock(q);
  return good;
}
static bool abq_find(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if(!ARG(0).l) RETI(0);
  struct abq_state *q=abq_of(vm,self);
  if(!q || !abq_lock(vm,q,false,NULL)) return false;
  bool found=false,good=true;
  for(uint32_t i=0; i<q->count; ++i) {
    uint32_t slot=abq_slot(q,i);
    uint64_t id=q->ids[slot];
    bool equal=key_eq(vm,ARG(0).l,abq_items(vm,q)[slot]);
    if(dvm_exception(vm)) { good=false; break; }
    /* equals may call back into this reentrant queue. */
    if(equal && i<q->count && q->ids[abq_slot(q,i)]==id) {
      found=true;
      if(builtin_is("remove")) abq_remove_at(vm,q,i);
      break;
    }
  }
  abq_unlock(q);
  if(!good) return false;
  RETI(found);
}
static bool abq_drain(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  if(!ARG(0).l || ARG(0).l==self) {
    dvm__throw(vm,ARG(0).l ? "java/lang/IllegalArgumentException" : "java/lang/NullPointerException","destination"); return false;
  }
  int32_t max=nargs>1 ? ARG(1).i : INT32_MAX;
  if(max<=0) RETI(0);
  struct abq_state *q=abq_of(vm,self);
  if(!q || !abq_lock(vm,q,false,NULL)) return false;
  uint32_t limit=q->count<(uint32_t)max ? q->count : (uint32_t)max,moved=0;
  bool good=true;
  while(moved<limit && q->count) {
    union dvm_value value={.l=abq_items(vm,q)[q->head]},ignored={0};
    uint64_t id=q->ids[q->head];
    if(!am_vcall(vm,ARG(0).l,"add","(Ljava/lang/Object;)Z",&value,1,&ignored)) { good=false; break; }
    if(q->count && q->ids[q->head]==id) abq_remove_at(vm,q,0);
    ++moved;
  }
  abq_unlock(q);
  if(!good) return false;
  RETI((int32_t)moved);
}
/* Insertions append increasing IDs. Removal preserves logical order even
 * when the backing array wraps. */
static uint32_t abq_after(const struct abq_state *q,uint64_t id)
{
  uint32_t lo=0,hi=q->count;
  while(lo<hi) {
    uint32_t mid=lo+(hi-lo)/2;
    if(q->ids[abq_slot(q,mid)]<=id) lo=mid+1;
    else hi=mid;
  }
  return lo;
}

/* Iterators cache one next element, as Android does: a successful hasNext
 * guarantees next even when another thread removes that element. Subsequent
 * steps skip removed insertion IDs and never fail on concurrent mutation. */
static void abq_iter_cache(struct dvm *vm,dvm_ref it,struct abq_state *q,uint64_t after)
{
  dvm_ref value=0;
  uint64_t id=0;
  uint32_t i=abq_after(q,after);
  if(i<q->count) {
    uint32_t slot=abq_slot(q,i);
    value=abq_items(vm,q)[slot];
    id=q->ids[slot];
  }
  (void)(dvm_set_field)(vm,it,"nextItem","Ljava/lang/Object;",(union dvm_value){.l=value});
  (void)(dvm_set_field)(vm,it,"nextId","J",(union dvm_value){.j=(int64_t)id});
}
static bool abq_iterator(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args; (void)nargs;
  struct abq_state *q=abq_of(vm,self);
  if(!q || !abq_lock(vm,q,false,NULL)) return false;
  dvm_ref it=dvm_new_object(vm,dvm_find_class(vm,"java/util/concurrent/ArrayBlockingQueue$Itr"));
  if(it) {
    (void)(dvm_set_field)(vm,it,"owner","Ljava/util/concurrent/ArrayBlockingQueue;",(union dvm_value){.l=self});
    abq_iter_cache(vm,it,q,0);
  }
  abq_unlock(q);
  if(!it) { dvm__throw(vm,"java/lang/OutOfMemoryError","queue iterator"); return false; }
  RETL(it);
}
static bool abq_iter_op(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args; (void)nargs;
  union dvm_value owner={0},next={0},id={0},last={0};
  (void)(dvm_get_field)(vm,self,"owner","Ljava/util/concurrent/ArrayBlockingQueue;",&owner);
  (void)(dvm_get_field)(vm,self,"nextItem","Ljava/lang/Object;",&next);
  (void)(dvm_get_field)(vm,self,"nextId","J",&id);
  (void)(dvm_get_field)(vm,self,"lastId","J",&last);
  const char *name=builtin_name(vm);
  if(dvm_streq(name,"hasNext")) RETI(next.l!=0);
  bool advance=dvm_streq(name,"next");
  if(advance && !next.l) { dvm__throw(vm,"java/util/NoSuchElementException","iterator exhausted"); return false; }
  if(!advance && !last.j) { dvm__throw(vm,"java/lang/IllegalStateException","iterator remove without next"); return false; }
  struct abq_state *q=abq_of(vm,owner.l);
  if(!q || !abq_lock(vm,q,false,NULL)) return false;
  if(advance) {
    (void)(dvm_set_field)(vm,self,"lastId","J",id);
    abq_iter_cache(vm,self,q,(uint64_t)id.j);
  } else {
    uint32_t i=abq_after(q,last.ju-1);
    if(i<q->count && q->ids[abq_slot(q,i)]==last.ju)
      abq_remove_at(vm,q,i);
    (void)(dvm_set_field)(vm,self,"lastId","J",(union dvm_value){.j=0});
  }
  abq_unlock(q);
  if(advance) RETL(next.l);
  RETV();
}
static bool abq_to_array(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  if(nargs && !ARG(0).l) { dvm__throw(vm,"java/lang/NullPointerException","array"); return false; }
  struct abq_state *q=abq_of(vm,self);
  if(!q || !abq_lock(vm,q,false,NULL)) return false;
  struct dvm_object *proto=nargs ? dvm__obj(vm,ARG(0).l) : NULL;
  const char *component=proto ? proto->cls->desc+1 : "Ljava/lang/Object;";
  dvm_ref result=proto && proto->length>=q->count ? ARG(0).l : dvm_new_array(vm,'L',component,q->count);
  bool good=result!=0;
  if(!good) dvm__throw(vm,"java/lang/OutOfMemoryError","queue array");
  struct dvm_class *element=dvm__class_by_desc(vm,component);
  dvm_ref *dest=dvm_array_data(vm,result);
  for(uint32_t i=0; good && i<q->count; ++i) {
    dvm_ref value=abq_items(vm,q)[abq_slot(q,i)];
    if(!dvm__class_assignable(vm,dvm_object_class(vm,value),element)) {
      dvm__throw(vm,"java/lang/ArrayStoreException","queue toArray"); good=false;
    } else dest[i]=value;
  }
  if(good && dvm_array_length(vm,result)>q->count) dest[q->count]=0;
  abq_unlock(q);
  if(!good) return false;
  RETL(result);
}
static bool abq_bulk_remove(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if(!ARG(0).l) { dvm__throw(vm,"java/lang/NullPointerException","collection"); return false; }
  bool retain=builtin_is("retainAll"),changed=false,good=true;
  union dvm_value it={0},has={0},item={0},contains={0},ignored={0};
  if(!abq_iterator(vm,self,NULL,0,&it)) return false;
  dvm_pin(vm,it.l);
  while(good) {
    good=am_vcall(vm,it.l,"hasNext","()Z",NULL,0,&has);
    if(!good || !has.i) break;
    good=am_vcall(vm,it.l,"next","()Ljava/lang/Object;",NULL,0,&item) &&
         am_vcall(vm,ARG(0).l,"contains","(Ljava/lang/Object;)Z",&item,1,&contains);
    if(good && (retain ? !contains.i : contains.i)) {
      good=am_vcall(vm,it.l,"remove","()V",NULL,0,&ignored);
      changed |= good;
    }
  }
  dvm_unpin(vm,it.l);
  if(!good) return false;
  RETI(changed);
}
static bool abq_add_all(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if(!ARG(0).l || ARG(0).l==self) { dvm__throw(vm,ARG(0).l ? "java/lang/IllegalArgumentException" : "java/lang/NullPointerException","collection"); return false; }
  union dvm_value it={0},has={0},item={0},ignored={0};
  if(!am_vcall(vm,ARG(0).l,"iterator","()Ljava/util/Iterator;",NULL,0,&it)) return false;
  dvm_pin(vm,it.l);
  bool good=true,changed=false;
  while(good) {
    good=am_vcall(vm,it.l,"hasNext","()Z",NULL,0,&has);
    if(!good || !has.i) break;
    good=am_vcall(vm,it.l,"next","()Ljava/lang/Object;",NULL,0,&item) &&
         am_vcall(vm,self,"add","(Ljava/lang/Object;)Z",&item,1,&ignored);
    if(good) changed=true;
  }
  dvm_unpin(vm,it.l);
  if(!good) return false;
  RETI(changed);
}
static const struct rt_field rt_abq_fields[]={ {"items","[Ljava/lang/Object;"},F_END };
static const struct rt_field rt_abq_iter_fields[]={
  {"owner","Ljava/util/concurrent/ArrayBlockingQueue;"},{"nextItem","Ljava/lang/Object;"},
  {"nextId","J"},{"lastId","J"},F_END
};
static const struct rt_method rt_abq_iter[]={
  M("hasNext","()Z",abq_iter_op),M("next","()Ljava/lang/Object;",abq_iter_op),M("remove","()V",abq_iter_op),M_END
};
static const struct rt_method rt_abq[]={
  M("<init>","(I)V",abq_init),M("<init>","(IZ)V",abq_init),M("<init>","(IZLjava/util/Collection;)V",abq_init),
  M("add","(Ljava/lang/Object;)Z",abq_transfer),M("offer","(Ljava/lang/Object;)Z",abq_transfer),
  M("offer","(Ljava/lang/Object;JLjava/util/concurrent/TimeUnit;)Z",abq_transfer),M("put","(Ljava/lang/Object;)V",abq_transfer),
  M("take","()Ljava/lang/Object;",abq_transfer),M("poll","()Ljava/lang/Object;",abq_transfer),
  M("poll","(JLjava/util/concurrent/TimeUnit;)Ljava/lang/Object;",abq_transfer),M("remove","()Ljava/lang/Object;",abq_transfer),
  M("peek","()Ljava/lang/Object;",abq_query),M("element","()Ljava/lang/Object;",abq_query),
  M("size","()I",abq_query),M("isEmpty","()Z",abq_query),M("remainingCapacity","()I",abq_query),M("clear","()V",abq_query),
  M("contains","(Ljava/lang/Object;)Z",abq_find),M("remove","(Ljava/lang/Object;)Z",abq_find),
  M("addAll","(Ljava/util/Collection;)Z",abq_add_all),
  M("drainTo","(Ljava/util/Collection;)I",abq_drain),M("drainTo","(Ljava/util/Collection;I)I",abq_drain),
  M("iterator","()Ljava/util/Iterator;",abq_iterator),M("toString","()Ljava/lang/String;",list_toString),
  M("toArray","()[Ljava/lang/Object;",abq_to_array),M("toArray","([Ljava/lang/Object;)[Ljava/lang/Object;",abq_to_array),
  M("removeAll","(Ljava/util/Collection;)Z",abq_bulk_remove),M("retainAll","(Ljava/util/Collection;)Z",abq_bulk_remove),M_END
};

/* Included after collection/comparison helpers. Storage is a binary min-heap,
 * shared with the collection readers, never with their list mutators. */
static bool pq_is_a(struct dvm *vm,dvm_ref ref,const char *desc)
{
  struct dvm_class *actual=dvm_object_class(vm,ref);
  struct dvm_class *type=dvm__class_by_desc(vm,desc);
  return actual && type && dvm__class_assignable(vm,actual,type);
}
static bool pq_compare(struct dvm *vm,dvm_ref self,dvm_ref a,dvm_ref b,int32_t *order)
{
  union dvm_value cmp= {0},result= {0};
  (void)(dvm_get_field)(vm,self,"comparator","Ljava/util/Comparator;",&cmp);
  uint32_t expected=list_of(vm,self)->mod_count;
  dvm_ref receiver=cmp.l ? cmp.l : a;
  struct dvm_class *cls=dvm_object_class(vm,receiver);
  struct dvm_method *method=cls ? dvm_find_method(vm,cls,cmp.l ? "compare" : "compareTo",
                            cmp.l ? "(Ljava/lang/Object;Ljava/lang/Object;)I" : "(Ljava/lang/Object;)I") : NULL;
  if(!method) {
    dvm__throw(vm,"java/lang/ClassCastException","queue element is not Comparable");
    return false;
  }
  union dvm_value args[]= {{.l=cmp.l ? a : b},{.l=b}};
  if(!dvm_call(vm,method,receiver,args,cmp.l ? 2 : 1,&result)) return false;
  *order=result.i;
  if(list_of(vm,self)->mod_count!=expected) {
    dvm__throw(vm,"java/util/ConcurrentModificationException",NULL);
    return false;
  }
  return true;
}
/* Compute a sift path before modifying storage. Comparisons may execute Java,
 * throw, or reenter the queue; none may leave a partially moved heap behind. */
static bool pq_path(struct dvm *vm,dvm_ref self,uint32_t start,dvm_ref value,
                    uint32_t size,bool down,uint32_t *path,unsigned *count)
{
  uint32_t at=start;
  *count=0;
  int32_t order=0;
  if(down) while(at<size/2) {
      struct rt_list *q=list_of(vm,self);
      uint32_t child=at*2+1;
      if(child+1<size) {
        if(!pq_compare(vm,self,q->items[child],q->items[child+1],&order)) return false;
        if(order>0) ++child;
      }
      q=list_of(vm,self);
      if(!pq_compare(vm,self,value,q->items[child],&order)) return false;
      if(order<=0) break;
      path[(*count)++]=child;
      at=child;
    }
  else while(at) {
      uint32_t parent=(at-1)/2;
      struct rt_list *q=list_of(vm,self);
      if(!pq_compare(vm,self,value,q->items[parent],&order)) return false;
      if(order>=0) break;
      path[(*count)++]=parent;
      at=parent;
    }
  return true;
}
static void pq_move(struct rt_list *q,uint32_t at,dvm_ref value,const uint32_t *path,unsigned count)
{
  for(unsigned i=0; i<count; ++i) {
    q->items[at]=q->items[path[i]];
    at=path[i];
  }
  q->items[at]=value;
}
static bool pq_offer(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  dvm_ref value=ARG(0).l;
  if(!value) {
    dvm__throw(vm,"java/lang/NullPointerException","queue element");
    return false;
  }
  union dvm_value cmp= {0};
  (void)(dvm_get_field)(vm,self,"comparator","Ljava/util/Comparator;",&cmp);
  /* Android 12 permits any non-null first element; comparisons (and the
   * Comparable cast) start only when a second element is offered. */
  if(!cmp.l && list_of(vm,self)->size && !pq_is_a(vm,value,"Ljava/lang/Comparable;")) {
    dvm__throw(vm,"java/lang/ClassCastException","queue element is not Comparable");
    return false;
  }
  struct rt_list *q=list_of(vm,self);
  if(q->size>=INT32_MAX) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","queue capacity");
    return false;
  }
  if(q->size==q->cap) {
    uint64_t cap=q->cap<64 ? (uint64_t)q->cap*2+2 : (uint64_t)q->cap+q->cap/2;
    if(cap>INT32_MAX) cap=INT32_MAX;
    struct rt_list *grown=list_resize(dvm__obj(vm,self),q,(uint32_t)cap);
    if(!grown) {
      dvm__throw(vm,"java/lang/OutOfMemoryError","queue capacity");
      return false;
    }
    q=grown;
  }
  uint32_t path[32];
  unsigned count=0;
  uint32_t size=q->size;
  if(!pq_path(vm,self,size,value,size,false,path,&count)) return false;
  q=list_of(vm,self);
  pq_move(q,size,value,path,count);
  ++q->size;
  ++q->mod_count;
  RETI(1);
}
static bool pq_remove_at(struct dvm *vm,dvm_ref self,uint32_t at,dvm_ref *moved)
{
  struct rt_list *q=list_of(vm,self);
  uint32_t size=q->size-1;
  *moved=0;
  if(at!=size) {
    dvm_ref value=q->items[size];
    uint32_t path[32];
    unsigned count=0;
    if(!pq_path(vm,self,at,value,size,true,path,&count)) return false;
    if(!count && !pq_path(vm,self,at,value,size,false,path,&count)) return false;
    q=list_of(vm,self);
    pq_move(q,at,value,path,count);
    if(count && path[count-1]<at) *moved=value;
  }
  q->items[size]=0;
  q->size=size;
  ++q->mod_count;
  return true;
}
static bool pq_head(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct rt_list *q=list_of(vm,self);
  const char *name=builtin_name(vm);
  if(!q->size) {
    if(dvm_streq(name,"remove") || dvm_streq(name,"element")) {
      dvm__throw(vm,"java/util/NoSuchElementException",NULL);
      return false;
    }
    RETL(0);
  }
  dvm_ref value=q->items[0],moved=0;
  if((dvm_streq(name,"poll") || dvm_streq(name,"remove") || dvm_streq(name,"take")) && !pq_remove_at(vm,self,0,&moved)) return false;
  RETL(value);
}
static bool pq_find(struct dvm *vm,dvm_ref self,dvm_ref value,int32_t *index)
{
  *index=-1;
  if(!value) return true;
  struct rt_list *q=list_of(vm,self);
  uint32_t expected=q->mod_count;
  for(uint32_t i=0; i<q->size; ++i) {
    bool equal=key_eq(vm,value,q->items[i]);
    if(dvm_exception(vm)) return false;
    q=list_of(vm,self);
    if(q->mod_count!=expected) {
      dvm__throw(vm,"java/util/ConcurrentModificationException",NULL);
      return false;
    }
    if(equal) {
      *index=(int32_t)i;
      break;
    }
  }
  return true;
}
static bool pq_remove_object(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  int32_t index=-1;
  if(!pq_find(vm,self,ARG(0).l,&index)) return false;
  if(index<0) RETI(0);
  dvm_ref moved=0;
  if(!pq_remove_at(vm,self,(uint32_t)index,&moved)) return false;
  RETI(1);
}
static bool pq_contains(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  int32_t index=-1;
  if(!pq_find(vm,self,ARG(0).l,&index)) return false;
  RETI(index>=0);
}
static bool pq_clear(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  struct rt_list *q=list_of(vm,self);
  memset(q->items,0,(size_t)q->size*sizeof *q->items);
  q->size=0;
  ++q->mod_count;
  RETV();
}
static bool pq_comparator(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value cmp= {0};
  (void)(dvm_get_field)(vm,self,"comparator","Ljava/util/Comparator;",&cmp);
  RETL(cmp.l);
}
static bool pq_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  const char *sig=dvm__builtin_method(vm)->sig;
  uint32_t capacity=11;
  dvm_ref collection=0,comparator=0;
  if(sig[1]=='I') {
    if(ARG(0).i<1) {
      dvm__throw(vm,"java/lang/IllegalArgumentException","initialCapacity < 1");
      return false;
    }
    capacity=(uint32_t)ARG(0).i;
    if(nargs>1) comparator=ARG(1).l;
  } else if(nargs && !strcmp(sig,"(Ljava/util/Comparator;)V")) comparator=ARG(0).l;
  else if(nargs) {
    collection=ARG(0).l;
    if(!collection) {
      dvm__throw(vm,"java/lang/NullPointerException","collection");
      return false;
    }
    if(pq_is_a(vm,collection,"Ljava/util/PriorityQueue;") || pq_is_a(vm,collection,"Ljava/util/SortedSet;")) {
      union dvm_value cmp= {0};
      if(!am_vcall(vm,collection,"comparator","()Ljava/util/Comparator;",NULL,0,&cmp)) return false;
      comparator=cmp.l;
    }
  }
  struct rt_list *q=list_alloc(dvm__obj(vm,self),capacity);
  if(!q) {
    dvm__throw(vm,"java/lang/OutOfMemoryError","queue capacity");
    return false;
  }
  (void)(dvm_set_field)(vm,self,"comparator","Ljava/util/Comparator;",(union dvm_value) {
    .l=comparator
  });
  if(collection) {
    union dvm_value values= {0};
    if(!am_vcall(vm,collection,"toArray","()[Ljava/lang/Object;",NULL,0,&values)) return false;
    q=list_of(vm,self);
    dvm_pin(vm,values.l);
    struct dvm_object *array=dvm__obj(vm,values.l);
    bool good=true;
    if(!array || array->kind!=DVM_OBJ_ARRAY || array->elem_kind!='L' || array->length>INT32_MAX) {
      dvm__throw(vm,"java/lang/IllegalArgumentException","collection.toArray");
      good=false;
    }
    if(good && array->length>q->cap) {
      struct rt_list *grown=list_resize(dvm__obj(vm,self),q,array->length);
      if(!grown) {
        dvm__throw(vm,"java/lang/OutOfMemoryError","queue capacity");
        good=false;
      } else {
        q=grown;
      }
    }
    if(good) {
      q->size=array->length;
      if(q->size) memcpy(q->items,array->data,(size_t)q->size*sizeof *q->items);
      for(uint32_t i=0; i<q->size; ++i) if(!q->items[i]) {
          dvm__throw(vm,"java/lang/NullPointerException","collection contains null");
          good=false;
          break;
        }
      /* Bottom-up heap construction is O(n), including unsorted input. */
      bool ordered=pq_is_a(vm,collection,"Ljava/util/SortedSet;") ||
                   !strcmp(dvm_object_class(vm,collection)->name,"java/util/PriorityQueue");
      for(uint32_t i=ordered ? 0 : q->size/2; good && i>0;) {
        --i;
        dvm_ref value=q->items[i];
        uint32_t path[32];
        unsigned count=0;
        good=pq_path(vm,self,i,value,q->size,true,path,&count);
        q=list_of(vm,self);
        if(good) pq_move(q,i,value,path,count);
      }
    }
    dvm_unpin(vm,values.l);
    if(!good) return false;
  }
  RETV();
}
static bool pq_add_all(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)nargs;
  if(!ARG(0).l) {
    dvm__throw(vm,"java/lang/NullPointerException","collection");
    return false;
  }
  if(ARG(0).l==self) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","queue.addAll(queue)");
    return false;
  }
  union dvm_value it= {0},has= {0},item= {0},ignored= {0};
  if(!am_vcall(vm,ARG(0).l,"iterator","()Ljava/util/Iterator;",NULL,0,&it)) return false;
  dvm_pin(vm,it.l);
  bool good=true,changed=false;
  while(good) {
    good=am_vcall(vm,it.l,"hasNext","()Z",NULL,0,&has);
    if(!good || !has.i) break;
    good=am_vcall(vm,it.l,"next","()Ljava/lang/Object;",NULL,0,&item) && pq_offer(vm,self,&item,1,&ignored);
    changed=true;
  }
  dvm_unpin(vm,it.l);
  if(!good) return false;
  RETI(changed);
}
static bool pq_iter_check(struct dvm *vm,dvm_ref self,dvm_ref *owner)
{
  union dvm_value ref= {0},expected= {0};
  (dvm_get_field)(vm,self,"owner","Ljava/util/PriorityQueue;",&ref);
  *owner=ref.l;
  (dvm_get_field)(vm,self,"expected","I",&expected);
  if((uint32_t)expected.i!=list_of(vm,*owner)->mod_count) {
    dvm__throw(vm,"java/util/ConcurrentModificationException",NULL);
    return false;
  }
  return true;
}
static bool pq_iterator(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  dvm_ref it=dvm_new_object(vm,dvm_find_class(vm,"java/util/PriorityQueue$Itr"));
  if(!it) return false;
  (dvm_set_field)(vm,it,"owner","Ljava/util/PriorityQueue;",(union dvm_value) {
    .l=self
  });
  rt_set_int(vm,it,"expected",(int32_t)list_of(vm,self)->mod_count);
  rt_set_int(vm,it,"last",-1);
  RETL(it);
}
static bool pq_iter_has(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  union dvm_value owner= {0},forget= {0};
  (dvm_get_field)(vm,self,"owner","Ljava/util/PriorityQueue;",&owner);
  (dvm_get_field)(vm,self,"forget","Ljava/util/ArrayList;",&forget);
  struct rt_list *pending=forget.l ? list_of(vm,forget.l) : NULL;
  RETI((uint32_t)rt_get_int(vm,self,"cursor")<list_of(vm,owner.l)->size ||
       (pending && (uint32_t)rt_get_int(vm,self,"forgotten")<pending->size));
}
static bool pq_iter_next(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  dvm_ref owner=0;
  if(!pq_iter_check(vm,self,&owner)) return false;
  struct rt_list *q=list_of(vm,owner);
  uint32_t cursor=(uint32_t)rt_get_int(vm,self,"cursor");
  if(cursor<q->size) {
    dvm_ref item=q->items[cursor];
    rt_set_int(vm,self,"last",(int32_t)cursor);
    rt_set_int(vm,self,"cursor",(int32_t)cursor+1);
    RETL(item);
  }
  union dvm_value forget= {0};
  (dvm_get_field)(vm,self,"forget","Ljava/util/ArrayList;",&forget);
  struct rt_list *pending=forget.l ? list_of(vm,forget.l) : NULL;
  uint32_t i=(uint32_t)rt_get_int(vm,self,"forgotten");
  if(!pending || i>=pending->size) {
    dvm__throw(vm,"java/util/NoSuchElementException",NULL);
    return false;
  }
  union dvm_value item= {.l=pending->items[i]};
  rt_set_int(vm,self,"forgotten",(int32_t)i+1);
  rt_set_int(vm,self,"last",-1);
  (dvm_set_field)(vm,self,"lastItem","Ljava/lang/Object;",item);
  RETL(item.l);
}
static bool pq_iter_remove(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  dvm_ref owner=0;
  if(!pq_iter_check(vm,self,&owner)) return false;
  int32_t last=rt_get_int(vm,self,"last");
  dvm_ref moved=0;
  if(last>=0) {
    if(!pq_remove_at(vm,owner,(uint32_t)last,&moved)) return false;
    rt_set_int(vm,self,"last",-1);
    if(!moved) rt_set_int(vm,self,"cursor",rt_get_int(vm,self,"cursor")-1);
    else {
      union dvm_value forget= {0},item= {.l=moved},ignored= {0};
      (dvm_get_field)(vm,self,"forget","Ljava/util/ArrayList;",&forget);
      if(!forget.l) {
        forget.l=coll_new_list(vm,"Ljava/util/ArrayList;");
        if(!forget.l) return false;
        (dvm_set_field)(vm,self,"forget","Ljava/util/ArrayList;",forget);
      }
      if(!list_add(vm,forget.l,&item,1,&ignored)) return false;
      if(!ignored.i) {
        dvm__throw(vm,"java/lang/OutOfMemoryError","queue iterator");
        return false;
      }
    }
  } else {
    union dvm_value item= {0};
    (dvm_get_field)(vm,self,"lastItem","Ljava/lang/Object;",&item);
    if(!item.l) {
      dvm__throw(vm,"java/lang/IllegalStateException",NULL);
      return false;
    }
    struct rt_list *q=list_of(vm,owner);
    for(uint32_t i=0; i<q->size; ++i) if(q->items[i]==item.l) {
        if(!pq_remove_at(vm,owner,i,&moved)) return false;
        break;
      }
    (dvm_set_field)(vm,self,"lastItem","Ljava/lang/Object;",(union dvm_value) {
      0
    });
  }
  rt_set_int(vm,self,"expected",(int32_t)list_of(vm,owner)->mod_count);
  RETV();
}
static const char *const rt_pq_iter_ifaces[]= {"Ljava/util/Iterator;",NULL};
static const struct rt_field rt_pq_fields[]= {{"comparator","Ljava/util/Comparator;"},F_END};
static const struct rt_field rt_pq_iter_fields[]= {
  {"owner","Ljava/util/PriorityQueue;"},{"forget","Ljava/util/ArrayList;"},{"lastItem","Ljava/lang/Object;"},
  {"cursor","I"},{"last","I"},{"expected","I"},{"forgotten","I"},F_END
};
static const struct rt_method rt_pq_iter[]= {
  M("hasNext","()Z",pq_iter_has),M("next","()Ljava/lang/Object;",pq_iter_next),M("remove","()V",pq_iter_remove),M_END
};
static const struct rt_method rt_priority_queue[]= {
  M("<init>","()V",pq_init),M("<init>","(I)V",pq_init),
  M("<init>","(Ljava/util/Comparator;)V",pq_init),M("<init>","(ILjava/util/Comparator;)V",pq_init),
  M("<init>","(Ljava/util/Collection;)V",pq_init),M("<init>","(Ljava/util/PriorityQueue;)V",pq_init),M("<init>","(Ljava/util/SortedSet;)V",pq_init),
  M("offer","(Ljava/lang/Object;)Z",pq_offer),M("add","(Ljava/lang/Object;)Z",pq_offer),
  M("addAll","(Ljava/util/Collection;)Z",pq_add_all),M("poll","()Ljava/lang/Object;",pq_head),
  M("remove","()Ljava/lang/Object;",pq_head),M("peek","()Ljava/lang/Object;",pq_head),M("element","()Ljava/lang/Object;",pq_head),
  M("remove","(Ljava/lang/Object;)Z",pq_remove_object),M("contains","(Ljava/lang/Object;)Z",pq_contains),
  M("size","()I",list_size),M("isEmpty","()Z",list_isEmpty),M("clear","()V",pq_clear),
  M("comparator","()Ljava/util/Comparator;",pq_comparator),M("iterator","()Ljava/util/Iterator;",pq_iterator),
  M("toArray","()[Ljava/lang/Object;",list_toArray),M("toArray","([Ljava/lang/Object;)[Ljava/lang/Object;",list_toArray),M_END
};

/* ---- java.util.concurrent.PriorityBlockingQueue ----------------------------
 *
 * The same heap as PriorityQueue (so elements come out in Comparator order,
 * not arrival order) with the blocking half of BlockingQueue on top.  It stays
 * a subclass of this VM's BlockingQueue so a cast to it holds; the heap
 * operations are the PriorityQueue builtins.  Unbounded, so put() and offer()
 * never wait. */
static bool pbq_put(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  union dvm_value accepted= {0};
  if(!pq_offer(vm,self,args,1,&accepted)) return false;
  (void)nargs;
  dvm_gil_notify_for(self);
  if(builtin_is("put")) RETV();
  RETI(1);
}

/* Waits until an element is queued or `wait_ms` has passed (negative: as long
 * as a blocking call may).  False when the VM is stopping. */
static bool pbq_wait(struct dvm *vm,dvm_ref self,int64_t wait_ms)
{
  struct rt_list *q=list_of(vm,self);
  if((q && q->size) || !dvm_on_bytecode_thread()) return true;
  const uint64_t deadline=dvm__now_ms()+(wait_ms<0 ? DVM_BLOCK_MAX_MS : (uint64_t)wait_ms);
  for(uint64_t now=dvm__now_ms(); now<deadline; now=dvm__now_ms()) {
    if(dvm_is_stopping(vm)) return false;
    dvm_ref thread=dvm__current_thread(vm);
    dvm__thread_set_state(vm,thread,wait_ms<0 ? DVM_THREAD_WAITING : DVM_THREAD_TIMED_WAITING);
    dvm_gil_wait_for(vm,self,(unsigned)(deadline-now));
    dvm__thread_set_state(vm,thread,DVM_THREAD_RUNNABLE);
    q=list_of(vm,self);
    if(q && q->size) break;
  }
  return true;
}
static bool pbq_take(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  if(!pbq_wait(vm,self,-1)) return false;
  struct rt_list *q=list_of(vm,self);
  if(!q || !q->size) {
    /* Same as BlockingQueue.take(): a thread with nothing to wait on parks. */
    dvm__throw(vm,"java/lang/InterruptedException","queue is empty");
    vm->parked=true;
    return false;
  }
  return pq_head(vm,self,args,nargs,out);
}
static bool pbq_poll_timed(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  if(nargs>=2 && !pbq_wait(vm,self,latch_timeout_ms(vm,args))) return false;
  return pq_head(vm,self,args,nargs,out);
}
static bool pbq_drain(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  dvm_ref destination=ARG(0).l;
  if(!destination || destination==self) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","drainTo destination must be a different collection");
    return false;
  }
  uint32_t limit=nargs>1 && ARG(1).i>=0 ? (uint32_t)ARG(1).i : UINT32_MAX;
  struct dvm_class *dc=dvm_object_class(vm,destination);
  struct dvm_method *add=dc ? dvm_find_method(vm,dc,"add","(Ljava/lang/Object;)Z") : NULL;
  uint32_t moved=0;
  for(struct rt_list *q=list_of(vm,self); add && q && q->size && moved<limit; q=list_of(vm,self)) {
    union dvm_value item= {.l=q->items[0]},accepted= {0};
    dvm_ref head=item.l,unused=0;
    dvm_pin(vm,head);
    bool good=dvm_call(vm,add,destination,&item,1,&accepted) && pq_remove_at(vm,self,0,&unused);
    dvm_unpin(vm,head);
    if(!good) return false;
    ++moved;
  }
  RETI((int32_t)moved);
}
static bool pbq_remaining(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)vm;
  (void)self;
  (void)args;
  (void)nargs;
  RETI(INT32_MAX);
}
static const struct rt_method rt_priority_blocking_queue[]= {
  M("<init>","()V",pq_init),M("<init>","(I)V",pq_init),M("<init>","(ILjava/util/Comparator;)V",pq_init),
  M("<init>","(Ljava/util/Collection;)V",pq_init),
  M("offer","(Ljava/lang/Object;)Z",pbq_put),M("add","(Ljava/lang/Object;)Z",pbq_put),M("put","(Ljava/lang/Object;)V",pbq_put),
  M("offer","(Ljava/lang/Object;JLjava/util/concurrent/TimeUnit;)Z",pbq_put),
  M("addAll","(Ljava/util/Collection;)Z",pq_add_all),
  M("poll","()Ljava/lang/Object;",pq_head),M("poll","(JLjava/util/concurrent/TimeUnit;)Ljava/lang/Object;",pbq_poll_timed),
  M("take","()Ljava/lang/Object;",pbq_take),M("remove","()Ljava/lang/Object;",pq_head),
  M("peek","()Ljava/lang/Object;",pq_head),M("element","()Ljava/lang/Object;",pq_head),
  M("remove","(Ljava/lang/Object;)Z",pq_remove_object),M("contains","(Ljava/lang/Object;)Z",pq_contains),
  M("clear","()V",pq_clear),M("comparator","()Ljava/util/Comparator;",pq_comparator),
  M("iterator","()Ljava/util/Iterator;",pq_iterator),
  M("drainTo","(Ljava/util/Collection;)I",pbq_drain),M("drainTo","(Ljava/util/Collection;I)I",pbq_drain),
  M("remainingCapacity","()I",pbq_remaining),
  M_END
};
