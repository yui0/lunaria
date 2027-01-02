/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Legacy HTTP client transport, using existing URL/TLS streams.
 * * This implementation does not turn status failures into transport failures.
 * * A response holds the single connection lease until EOF or stream close.
 */
static const struct rt_field rt_http_client_fields[]= {
  {"params","Lorg/apache/http/params/HttpParams;"},{"manager","Lorg/apache/http/conn/ClientConnectionManager;"},
  {"connection","Ljava/net/HttpURLConnection;"},{"shutdown","Z"},{"executing","Z"},{"readers","I"},{"releasePending","Z"},
  {"socketFactory","Ljavax/net/ssl/SSLSocketFactory;"},{"hostnameVerifier","Ljavax/net/ssl/HostnameVerifier;"},F_END
};
static const struct rt_field rt_http_manager_fields[]= {{"client","Lorg/apache/http/impl/client/AbstractHttpClient;"},F_END};
static const struct rt_field rt_http_managed_stream_fields[]= {
  {"client","Lorg/apache/http/impl/client/AbstractHttpClient;"},{"connection","Ljava/net/HttpURLConnection;"},
  {"request","Lorg/apache/http/client/methods/HttpUriRequest;"},
  {"delegate","Ljava/io/InputStream;"},{"closed","Z"},{"eof","Z"},F_END
};
static const char *const rt_http_client_iface[]= {"Lorg/apache/http/client/HttpClient;",NULL};
static const char *const rt_http_manager_iface[]= {"Lorg/apache/http/conn/ClientConnectionManager;",NULL};
static bool http_client_flag(struct dvm *vm,dvm_ref self,const char *name)
{
  union dvm_value r= {0};
  (dvm_get_field)(vm,self,name,"Z",&r);
  return r.i!=0;
}
static bool http_client_unsupported(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  (void)args;
  (void)nargs;
  (void)out;
  dvm__throw(vm,"java/lang/UnsupportedOperationException","Legacy HTTP API not implemented: %s",builtin_name(vm));
  return false;
}
static bool http_client_init(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)out;
  dvm_ref params=0;
  if(nargs==2 && ARG(0).l) {
    /* Transport runs over URL/TLS streams, so the manager is only the object the caller reads
     * the scheme registry from; a manager built on the builtin base also shuts this client down. */
    (dvm_set_field)(vm,self,"manager","Lorg/apache/http/conn/ClientConnectionManager;",ARG(0));
    (dvm_set_field)(vm,ARG(0).l,"client","Lorg/apache/http/impl/client/AbstractHttpClient;",(union dvm_value) {
      .l=self
    });
  }
  if(nargs)params=ARG(nargs-1).l;
  if(!params)params=dvm_new_object(vm,dvm_find_class(vm,"org/apache/http/params/BasicHttpParams"));
  if(!params)return false;
  (dvm_set_field)(vm,self,"params","Lorg/apache/http/params/HttpParams;",(union dvm_value) {
    .l=params
  });
  RETV();
}
static bool http_client_params(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  dvm_ref params=http_params_field(vm,self,"params","Lorg/apache/http/params/HttpParams;");
  if(!params) {
    union dvm_value ignored= {0};
    if(!http_client_init(vm,self,NULL,0,&ignored))return false;
    params=http_params_field(vm,self,"params","Lorg/apache/http/params/HttpParams;");
  }
  RETL(params);
}
static bool http_client_manager(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  dvm_ref manager=http_params_field(vm,self,"manager","Lorg/apache/http/conn/ClientConnectionManager;");
  if(!manager) {
    manager=dvm_new_object(vm,dvm_find_class(vm,"org/apache/http/impl/conn/SingleClientConnManager"));
    if(!manager)return false;
    (dvm_set_field)(vm,manager,"client","Lorg/apache/http/impl/client/AbstractHttpClient;",(union dvm_value) {
      .l=self
    });
    (dvm_set_field)(vm,self,"manager","Lorg/apache/http/conn/ClientConnectionManager;",(union dvm_value) {
      .l=manager
    });
  }
  RETL(manager);
}
static bool http_client_release(struct dvm *vm,dvm_ref client,dvm_ref connection)
{
  if(http_params_field(vm,client,"connection","Ljava/net/HttpURLConnection;")!=connection) {
    union dvm_value ignored= {0};
    return !connection || conn_disconnect(vm,connection,NULL,0,&ignored);
  }
  union dvm_value readers= {0};
  (dvm_get_field)(vm,client,"readers","I",&readers);
  if(readers.i) {
    (dvm_set_field)(vm,client,"releasePending","Z",(union dvm_value) {
      .i=1
    });
    return true;
  }
  (dvm_set_field)(vm,client,"releasePending","Z",(union dvm_value) {
    0
  });
  if(http_params_field(vm,client,"connection","Ljava/net/HttpURLConnection;")==connection)
    (dvm_set_field)(vm,client,"connection","Ljava/net/HttpURLConnection;",(union dvm_value) {
    0
  });
  union dvm_value ignored= {0};
  return !connection || conn_disconnect(vm,connection,NULL,0,&ignored);
}
static bool http_client_abort_request(struct dvm *vm,dvm_ref request)
{
  dvm_ref client=http_params_field(vm,request,"activeClient","Lorg/apache/http/impl/client/AbstractHttpClient;"),connection=http_params_field(vm,request,"activeConnection","Ljava/net/HttpURLConnection;");
  return !client || !connection || http_client_release(vm,client,connection);
}
static bool http_client_shutdown(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  dvm_ref client=http_params_field(vm,self,"client","Lorg/apache/http/impl/client/AbstractHttpClient;");
  if(client) {
    (dvm_set_field)(vm,client,"shutdown","Z",(union dvm_value) {
      .i=1
    });
    if(!http_client_release(vm,client,http_params_field(vm,client,"connection","Ljava/net/HttpURLConnection;")))return false;
  }
  RETV();
}
static bool http_client_stream_close(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)args;
  (void)nargs;
  (void)out;
  if(http_client_flag(vm,self,"closed"))RETV();
  (dvm_set_field)(vm,self,"closed","Z",(union dvm_value) {
    .i=1
  });
  dvm_ref delegate=http_params_field(vm,self,"delegate","Ljava/io/InputStream;"),client=http_params_field(vm,self,"client","Lorg/apache/http/impl/client/AbstractHttpClient;"),connection=http_params_field(vm,self,"connection","Ljava/net/HttpURLConnection;");
  union dvm_value readers= {0};
  (dvm_get_field)(vm,client,"readers","I",&readers);
  if(readers.i)return http_client_release(vm,client,connection);
  union dvm_value ignored= {0};
  bool good=am_vcall(vm,delegate,"close","()V",NULL,0,&ignored);
  dvm_ref failure=dvm_exception(vm);
  if(failure)dvm_clear_exception(vm);
  bool released=http_client_release(vm,client,connection);
  if(failure)vm->exception=failure;
  return good && released;
}
static bool http_client_stream_read(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  if(http_client_flag(vm,self,"closed")) {
    dvm__throw(vm,"java/io/IOException","Attempted read from closed HTTP stream");
    return false;
  }
  if(http_client_flag(vm,self,"eof")) {
    if(builtin_is("read")) {
      if(nargs) {
        if(!ARG(0).l) {
          dvm__throw(vm,"java/lang/NullPointerException","buffer");
          return false;
        }
        uint32_t size=dvm_array_length(vm,ARG(0).l);
        int32_t offset=nargs==3 ? ARG(1).i : 0,count=nargs==3 ? ARG(2).i : (int32_t)size;
        if(offset<0 || count<0 || (uint32_t)offset>size || (uint32_t)count>size-(uint32_t)offset) {
          dvm__throw(vm,"java/lang/IndexOutOfBoundsException","buffer");
          return false;
        }
        RETI(count ? -1 : 0);
      }
      RETI(-1);
    }
    if(builtin_is("skip"))RETJ(0);
    RETI(0);
  }
  dvm_ref client=http_params_field(vm,self,"client","Lorg/apache/http/impl/client/AbstractHttpClient;");
  dvm_ref request=http_params_field(vm,self,"request","Lorg/apache/http/client/methods/HttpUriRequest;");
  union dvm_value aborted= {0};
  if(request && !am_vcall(vm,request,"isAborted","()Z",NULL,0,&aborted))return false;
  if(aborted.i) {
    union dvm_value ignored= {0};
    if(!http_client_stream_close(vm,self,NULL,0,&ignored))return false;
    dvm__throw(vm,"java/io/InterruptedIOException","Request aborted");
    return false;
  }
  if(http_client_flag(vm,client,"shutdown")) {
    dvm__throw(vm,"java/io/IOException","Connection manager shut down");
    return false;
  }
  dvm_ref delegate=http_params_field(vm,self,"delegate","Ljava/io/InputStream;");
  union dvm_value readers= {0};
  (dvm_get_field)(vm,client,"readers","I",&readers);
  ++readers.i;
  (dvm_set_field)(vm,client,"readers","I",readers);
  bool good=am_vcall(vm,delegate,builtin_name(vm),builtin_sig(vm),args,nargs,out);
  dvm_ref failure=dvm_exception(vm);
  if(good && request && !am_vcall(vm,request,"isAborted","()Z",NULL,0,&aborted)) {
    good=false;
    failure=dvm_exception(vm);
  }
  (dvm_get_field)(vm,client,"readers","I",&readers);
  --readers.i;
  (dvm_set_field)(vm,client,"readers","I",readers);
  if(good && builtin_is("read") && out->i<0) {
    (dvm_set_field)(vm,self,"eof","Z",(union dvm_value) {
      .i=1
    });
    (dvm_set_field)(vm,client,"releasePending","Z",(union dvm_value) {
      .i=1
    });
  }
  if(aborted.i)(dvm_set_field)(vm,client,"releasePending","Z",(union dvm_value) {
    .i=1
  });
  if(!readers.i && (http_client_flag(vm,client,"shutdown") || http_client_flag(vm,client,"releasePending"))) {
    if(failure)dvm_clear_exception(vm);
    dvm_ref connection=http_params_field(vm,self,"connection","Ljava/net/HttpURLConnection;");
    bool released=http_client_release(vm,client,connection);
    if(failure)vm->exception=failure;
    good=good && released;
  }
  if(good && http_client_flag(vm,client,"shutdown")) {
    dvm__throw(vm,"java/io/IOException","Connection manager shut down");
    return false;
  }
  if(good && aborted.i) {
    dvm__throw(vm,"java/io/InterruptedIOException","Request aborted");
    return false;
  }
  return good;
}
static bool http_client_setting(struct dvm *vm,dvm_ref request,dvm_ref client,const char *key,int32_t fallback,bool boolean,int32_t *value)
{
  union dvm_value params= {0},local= {0},query[2]= {{.l=dvm_new_string(vm,key)},{.i=fallback}};
  if(!am_vcall(vm,request,"getParams","()Lorg/apache/http/params/HttpParams;",NULL,0,&params) || !am_vcall(vm,params.l,"getParameter","(Ljava/lang/String;)Ljava/lang/Object;",query,1,&local))return false;
  if(!local.l && !http_client_params(vm,client,NULL,0,&params))return false;
  union dvm_value result= {0};
  if(!am_vcall(vm,params.l,boolean ? "getBooleanParameter" : "getIntParameter",boolean ? "(Ljava/lang/String;Z)Z" : "(Ljava/lang/String;I)I",query,2,&result))return false;
  *value=result.i;
  return true;
}
static bool http_client_object_setting(struct dvm *vm,dvm_ref request,dvm_ref client,const char *key,union dvm_value *out)
{
  union dvm_value params= {0},query= {.l=dvm_new_string(vm,key)};
  if(!am_vcall(vm,request,"getParams","()Lorg/apache/http/params/HttpParams;",NULL,0,&params) || !am_vcall(vm,params.l,"getParameter","(Ljava/lang/String;)Ljava/lang/Object;",&query,1,out))return false;
  if(!out->l) {
    if(!http_client_params(vm,client,NULL,0,&params))return false;
    return am_vcall(vm,params.l,"getParameter","(Ljava/lang/String;)Ljava/lang/Object;",&query,1,out);
  }
  return true;
}
static bool http_client_same_origin(struct dvm *vm,dvm_ref a,dvm_ref b,bool *same)
{
  *same=true;
  const char *methods[]= {"getScheme","getHost"};
  for(unsigned i=0; i<2; ++i) {
    union dvm_value x= {0},y= {0};
    if(!am_vcall(vm,a,methods[i],"()Ljava/lang/String;",NULL,0,&x) || !am_vcall(vm,b,methods[i],"()Ljava/lang/String;",NULL,0,&y))return false;
    if(!x.l || !y.l || strcasecmp(dvm_string_utf8(vm,x.l),dvm_string_utf8(vm,y.l)))*same=false;
  }
  union dvm_value x= {0},y= {0};
  if(!am_vcall(vm,a,"getPort","()I",NULL,0,&x) || !am_vcall(vm,b,"getPort","()I",NULL,0,&y))return false;
  dvm_ref objects[]= {a,b};
  union dvm_value *ports[]= {&x,&y};
  for(unsigned i=0; i<2; ++i)if(ports[i]->i<0) {
      union dvm_value scheme= {0};
      if(!am_vcall(vm,objects[i],"getScheme","()Ljava/lang/String;",NULL,0,&scheme))return false;
      const char *s=scheme.l ? dvm_string_utf8(vm,scheme.l) : "";
      ports[i]->i=!strcasecmp(s,"https") ? 443 : !strcasecmp(s,"http") ? 80 : -1;
    }
  if(x.i!=y.i)*same=false;
  return true;
}
static bool http_client_prepare_tls(struct dvm *vm,dvm_ref self,dvm_ref connection)
{
  if(!object_is_a(vm,connection,"javax/net/ssl/HttpsURLConnection"))return true;
  dvm_ref factory=http_params_field(vm,self,"socketFactory","Ljavax/net/ssl/SSLSocketFactory;");
  union dvm_value r= {0};
  if(!factory) {
    union dvm_value protocol= {.l=dvm_new_string(vm,"TLS")};
    struct dvm_method *get=dvm_lookup(vm,"javax/net/ssl/SSLContext","getInstance","(Ljava/lang/String;)Ljavax/net/ssl/SSLContext;");
    if(!get || !dvm_call(vm,get,0,&protocol,1,&r))return false;
    dvm_ref context=r.l;
    union dvm_value init[3]= {{0}};
    if(!am_vcall(vm,context,"init","([Ljavax/net/ssl/KeyManager;[Ljavax/net/ssl/TrustManager;Ljava/security/SecureRandom;)V",init,3,&r) || !am_vcall(vm,context,"getSocketFactory","()Ljavax/net/ssl/SSLSocketFactory;",NULL,0,&r))return false;
    factory=r.l;
    (dvm_set_field)(vm,self,"socketFactory","Ljavax/net/ssl/SSLSocketFactory;",r);
  }
  dvm_ref verifier=http_params_field(vm,self,"hostnameVerifier","Ljavax/net/ssl/HostnameVerifier;");
  if(!verifier) {
    verifier=dvm_new_object(vm,dvm_find_class(vm,"lunaria/net/HostnameVerifier"));
    if(!verifier)return false;
    (dvm_set_field)(vm,self,"hostnameVerifier","Ljavax/net/ssl/HostnameVerifier;",(union dvm_value) {
      .l=verifier
    });
  }
  union dvm_value value= {.l=factory};
  if(!am_vcall(vm,connection,"setSSLSocketFactory","(Ljavax/net/ssl/SSLSocketFactory;)V",&value,1,&r))return false;
  value.l=verifier;
  return am_vcall(vm,connection,"setHostnameVerifier","(Ljavax/net/ssl/HostnameVerifier;)V",&value,1,&r);
}
static bool http_client_execute_impl(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  dvm_ref request=ARG(0).l;
  if(nargs>1 && ARG(1).l) {
    dvm__throw(vm,"java/lang/UnsupportedOperationException","Custom HTTP contexts are not implemented");
    return false;
  }
  if(!request) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","HTTP request may not be null");
    return false;
  }
  if(http_client_flag(vm,self,"shutdown")) {
    dvm__throw(vm,"java/lang/IllegalStateException","Connection manager has been shut down");
    return false;
  }
  if(http_params_field(vm,self,"connection","Ljava/net/HttpURLConnection;")) {
    dvm__throw(vm,"java/lang/IllegalStateException","Connection still allocated; consume the previous response");
    return false;
  }
  union dvm_value aborted= {0},uri= {0},method= {0},entity= {0},r= {0};
  if(!am_vcall(vm,request,"isAborted","()Z",NULL,0,&aborted))return false;
  if(aborted.i) {
    dvm__throw(vm,"java/io/InterruptedIOException","Request aborted");
    return false;
  }
  union dvm_value configured_version= {0};
  if(!http_client_object_setting(vm,request,self,"http.protocol.version",&configured_version))return false;
  if(configured_version.l) {
    union dvm_value protocol= {0},major= {0},minor= {0};
    if(!object_is_a(vm,configured_version.l,"org/apache/http/ProtocolVersion")) {
      dvm__throw(vm,"java/lang/ClassCastException","ProtocolVersion");
      return false;
    }
    if(!am_vcall(vm,configured_version.l,"getProtocol","()Ljava/lang/String;",NULL,0,&protocol) || !am_vcall(vm,configured_version.l,"getMajor","()I",NULL,0,&major) || !am_vcall(vm,configured_version.l,"getMinor","()I",NULL,0,&minor))return false;
    if(!protocol.l || strcmp(dvm_string_utf8(vm,protocol.l),"HTTP") || major.i!=1 || minor.i!=1) {
      dvm__throw(vm,"java/lang/UnsupportedOperationException","Only HTTP/1.1 requests are implemented");
      return false;
    }
  }
  if(!am_vcall(vm,request,"getURI","()Ljava/net/URI;",NULL,0,&uri) || !uri.l) {
    if(!dvm_exception(vm))dvm__throw(vm,"org/apache/http/client/ClientProtocolException","Target host is not specified");
    return false;
  }
  int32_t redirecting=1,max_redirects=100,circular=0,reject_relative=0;
  if(!http_client_setting(vm,request,self,"http.protocol.handle-redirects",1,true,&redirecting) || !http_client_setting(vm,request,self,"http.protocol.max-redirects",100,false,&max_redirects) ||
      !http_client_setting(vm,request,self,"http.protocol.allow-circular-redirects",0,true,&circular) || !http_client_setting(vm,request,self,"http.protocol.reject-relative-redirect",0,true,&reject_relative))return false;
  unsigned redirects=0;
  bool redirected=false,strip_sensitive=false;
  dvm_ref locations=coll_new_list(vm,"Ljava/util/ArrayList;");
  if(!locations)return false;
next_hop:
  ;
  if(!am_vcall(vm,uri.l,"getScheme","()Ljava/lang/String;",NULL,0,&r))return false;
  const char *scheme=r.l ? dvm_string_utf8(vm,r.l) : "";
  if(strcasecmp(scheme,"http") && strcasecmp(scheme,"https")) {
    dvm__throw(vm,"org/apache/http/client/ClientProtocolException","Unsupported HTTP scheme");
    return false;
  }
  if(!am_vcall(vm,uri.l,"getHost","()Ljava/lang/String;",NULL,0,&r))return false;
  if(!r.l || !dvm_string_utf8_length(vm,r.l)) {
    dvm__throw(vm,"org/apache/http/client/ClientProtocolException","Target host is not specified");
    return false;
  }
  if(!am_vcall(vm,uri.l,"toASCIIString","()Ljava/lang/String;",NULL,0,&r))return false;
  dvm_ref url=dvm_new_object(vm,dvm_find_class(vm,"java/net/URL"));
  union dvm_value spec=r;
  if(!url || !url_init(vm,url,&spec,1,&r) || !url_openConnection(vm,url,NULL,0,&r))return false;
  dvm_ref connection=r.l;
  struct rt_conn *c=conn_of(vm,connection);
  if(!c) {
    dvm__throw(vm,"org/apache/http/client/ClientProtocolException","Not an HTTP URL");
    return false;
  }
  if(!http_client_prepare_tls(vm,self,connection))return false;
  c->independent_client=true;
  c->follow=false;
  if(!redirected) {
    if(!am_vcall(vm,request,"getMethod","()Ljava/lang/String;",NULL,0,&method))return false;
  }
  else method.l=dvm_new_string(vm,"GET");
  if(!conn_setRequestMethod(vm,connection,&method,1,&r))return false;
  int32_t connect_timeout=0,read_timeout=0;
  if(!http_client_setting(vm,request,self,"http.connection.timeout",0,false,&connect_timeout) || !http_client_setting(vm,request,self,"http.socket.timeout",0,false,&read_timeout))return false;
  union dvm_value timeout= {.i=connect_timeout};
  if(!conn_setConnectTimeout(vm,connection,&timeout,1,&r))return false;
  timeout.i=read_timeout;
  if(!conn_setReadTimeout(vm,connection,&timeout,1,&r))return false;
  if(!am_vcall(vm,request,"getAllHeaders","()[Lorg/apache/http/Header;",NULL,0,&r))return false;
  dvm_ref headers=r.l;
  for(uint32_t i=0; i<dvm_array_length(vm,headers); ++i) {
    dvm_ref header=((dvm_ref *)dvm_array_data(vm,headers))[i];
    union dvm_value pair[2]= {{0}};
    if(!am_vcall(vm,header,"getName","()Ljava/lang/String;",NULL,0,&pair[0]) || !am_vcall(vm,header,"getValue","()Ljava/lang/String;",NULL,0,&pair[1]))return false;
    const char *name=pair[0].l ? dvm_string_utf8(vm,pair[0].l) : "";
    if(strip_sensitive && (!strcasecmp(name,"Authorization") || !strcasecmp(name,"Proxy-Authorization") || !strcasecmp(name,"Cookie")))continue;
    if(!conn_addRequestProperty(vm,connection,pair,2,&r))return false;
  }
  union dvm_value agent= {0};
  if(!http_client_object_setting(vm,request,self,"http.useragent",&agent))return false;
  if(agent.l) {
    if(!object_is_a(vm,agent.l,"java/lang/String")) {
      dvm__throw(vm,"java/lang/ClassCastException","User-Agent string");
      return false;
    }
    bool present=false;
    for(int j=0; j<c->nhdrs; ++j)present|=!strcasecmp(c->hdrs[j].name,"User-Agent");
    if(!present) {
      union dvm_value pair[2]= {{.l=dvm_new_string(vm,"User-Agent")},agent};
      if(!conn_addRequestProperty(vm,connection,pair,2,&r))return false;
    }
  }
  if(!redirected && object_is_a(vm,request,"org/apache/http/HttpEntityEnclosingRequest")) {
    if(!am_vcall(vm,request,"getEntity","()Lorg/apache/http/HttpEntity;",NULL,0,&entity))return false;
    if(entity.l) {
      const char *getters[]= {"getContentType","getContentEncoding"};
      for(unsigned i=0; i<2; ++i) {
        union dvm_value header= {0},pair[2]= {{0}};
        if(!am_vcall(vm,entity.l,getters[i],"()Lorg/apache/http/Header;",NULL,0,&header))return false;
        if(header.l) {
          if(!am_vcall(vm,header.l,"getName","()Ljava/lang/String;",NULL,0,&pair[0]) || !am_vcall(vm,header.l,"getValue","()Ljava/lang/String;",NULL,0,&pair[1]))return false;
          const char *name=dvm_string_utf8(vm,pair[0].l);
          bool present=false;
          for(int j=0; j<c->nhdrs; ++j)present|=!strcasecmp(c->hdrs[j].name,name);
          if(!present && !conn_addRequestProperty(vm,connection,pair,2,&r))return false;
        }
      }
      union dvm_value enabled= {.i=1};
      if(!conn_setDoOutput(vm,connection,&enabled,1,&r) || !conn_getOutputStream(vm,connection,NULL,0,&r))return false;
      union dvm_value output=r;
      if(!am_vcall(vm,entity.l,"writeTo","(Ljava/io/OutputStream;)V",&output,1,&r))return false;
    }
  }
  if(!am_vcall(vm,request,"isAborted","()Z",NULL,0,&aborted))return false;
  if(aborted.i || http_client_flag(vm,self,"shutdown")) {
    conn_disconnect(vm,connection,NULL,0,&r);
    dvm__throw(vm,"java/io/InterruptedIOException","Request aborted");
    return false;
  }
  if(!conn_getResponseCode(vm,connection,NULL,0,&r))return false;
  int code=r.i;
  if(redirecting && (code==301 || code==302 || code==303 || code==307)) {
    if(max_redirects<0 || redirects>=(unsigned)max_redirects) {
      conn_disconnect(vm,connection,NULL,0,&r);
      dvm__throw(vm,"org/apache/http/client/ClientProtocolException","Maximum redirects exceeded");
      return false;
    }
    const char *location=NULL;
    for(int i=0; i<c->resp.nheaders; ++i)if(!strcasecmp(c->resp.headers[i].name,"Location")) {
        location=c->resp.headers[i].value;
        break;
      }
    if(!location) {
      conn_disconnect(vm,connection,NULL,0,&r);
      dvm__throw(vm,"org/apache/http/client/ClientProtocolException","Redirect response has no Location");
      return false;
    }
    union dvm_value target= {.l=dvm_new_string(vm,location)},child= {0};
    dvm_ref candidate=dvm_new_object(vm,dvm_find_class(vm,"java/net/URI"));
    bool good=candidate && juri_init(vm,candidate,&target,1,&child);
    union dvm_value absolute= {0};
    good=good && am_vcall(vm,candidate,"isAbsolute","()Z",NULL,0,&absolute);
    if(good && reject_relative && !absolute.i) {
      dvm__throw(vm,"org/apache/http/client/ClientProtocolException","Relative redirects are disabled");
      good=false;
    }
    if(good) {
      target.l=candidate;
      good=am_vcall(vm,uri.l,"resolve","(Ljava/net/URI;)Ljava/net/URI;",&target,1,&child);
    }
    dvm_ref failure=dvm_exception(vm);
    if(failure)dvm_clear_exception(vm);
    conn_disconnect(vm,connection,NULL,0,&r);
    if(!good) {
      if(failure) {
        dvm__throw(vm,"org/apache/http/client/ClientProtocolException","Invalid redirect URI");
        (dvm_set_field)(vm,dvm_exception(vm),"cause","Ljava/lang/Throwable;",(union dvm_value) {
          .l=failure
        });
      }
      return false;
    }
    union dvm_value found= {0};
    if(!am_vcall(vm,locations,"contains","(Ljava/lang/Object;)Z",&child,1,&found))return false;
    if(!circular && found.i) {
      dvm__throw(vm,"org/apache/http/client/ClientProtocolException","Circular redirect");
      return false;
    }
    if(!am_vcall(vm,locations,"add","(Ljava/lang/Object;)Z",&child,1,&r))return false;
    bool same=false;
    if(!http_client_same_origin(vm,uri.l,child.l,&same))return false;
    strip_sensitive|=!same;
    uri=child;
    redirected=true;
    ++redirects;
    goto next_hop;
  }
  if(!am_vcall(vm,request,"isAborted","()Z",NULL,0,&aborted))return false;
  if(aborted.i || http_client_flag(vm,self,"shutdown")) {
    conn_disconnect(vm,connection,NULL,0,&r);
    dvm__throw(vm,"java/io/InterruptedIOException","Request aborted");
    return false;
  }
  /* Preserve the actual wire protocol and reason, including nonstandard
   * reason phrases. No status-to-reason lookup is substituted. */
  int major=0,minor=0,status=0,consumed=0;
  if(!c->resp.status_line || sscanf(c->resp.status_line,"HTTP/%d.%d %d%n",&major,&minor,&status,&consumed)!=3 || major<0 || minor<0 || status<100 || status>999) {
    conn_disconnect(vm,connection,NULL,0,&r);
    dvm__throw(vm,"org/apache/http/client/ClientProtocolException","Invalid HTTP status line");
    return false;
  }
  const char *reason=c->resp.status_line+consumed;
  while(*reason==' ')++reason;
  union dvm_value line[3]= {{.l=http_version_new(vm,major,minor)},{.i=status},{.l=dvm_new_string(vm,reason)}};
  dvm_ref response=dvm_new_object(vm,dvm_find_class(vm,"org/apache/http/message/BasicHttpResponse"));
  if(!response || !http_response_init(vm,response,line,3,&r))return false;
  for(int i=0; i<c->resp.nheaders; ++i) {
    union dvm_value pair[2]= {{.l=dvm_new_string(vm,c->resp.headers[i].name)},{.l=dvm_new_string(vm,c->resp.headers[i].value)}};
    if(!am_vcall(vm,response,"addHeader","(Ljava/lang/String;Ljava/lang/String;)V",pair,2,&r))return false;
  }
  bool bodyless=!strcmp(dvm_string_utf8(vm,method.l),"HEAD") || status==204 || status==304 || status<200;
  if(bodyless) {
    if(!conn_disconnect(vm,connection,NULL,0,&r))return false;
    RETL(response);
  }
  dvm_ref basic=dvm_new_object(vm,dvm_find_class(vm,"org/apache/http/entity/BasicHttpEntity"));
  if(!basic || !http_entity_basic_init(vm,basic,NULL,0,&r))return false;
  union dvm_value stream= {0};
  bool good=status>=400 ? conn_getErrorStream(vm,connection,NULL,0,&stream) : conn_getInputStream(vm,connection,NULL,0,&stream);
  if(!good)return false;
  if(!stream.l) {
    dvm_ref empty=dvm_new_array(vm,'B',"B",0);
    stream.l=dvm_new_object(vm,dvm_find_class(vm,"java/io/ByteArrayInputStream"));
    union dvm_value a= {.l=empty};
    if(!stream.l || !am_vcall(vm,stream.l,"<init>","([B)V",&a,1,&r))return false;
  }
  dvm_ref managed=dvm_new_object(vm,dvm_find_class(vm,"lunaria/http/ManagedEntityStream"));
  if(!managed)return false;
  (dvm_set_field)(vm,managed,"delegate","Ljava/io/InputStream;",stream);
  (dvm_set_field)(vm,managed,"client","Lorg/apache/http/impl/client/AbstractHttpClient;",(union dvm_value) {
    .l=self
  });
  (dvm_set_field)(vm,managed,"connection","Ljava/net/HttpURLConnection;",(union dvm_value) {
    .l=connection
  });
  (dvm_set_field)(vm,managed,"request","Lorg/apache/http/client/methods/HttpUriRequest;",(union dvm_value) {
    .l=request
  });
  stream.l=managed;
  if(!http_entity_set_content(vm,basic,&stream,1,&r))return false;
  union dvm_value length= {.j=c->resp.content_length};
  if(!http_entity_set_length(vm,basic,&length,1,&r))return false;
  (dvm_set_field)(vm,basic,"chunked","Z",(union dvm_value) {
    .i=c->resp.chunked
  });
  const char *names[]= {"Content-Type","Content-Encoding"},*setters[]= {"setContentType","setContentEncoding"};
  for(unsigned i=0; i<2; ++i)for(int j=0; j<c->resp.nheaders; ++j)if(!strcasecmp(c->resp.headers[j].name,names[i])) {
        union dvm_value value= {.l=dvm_new_string(vm,c->resp.headers[j].value)};
        if(!am_vcall(vm,basic,setters[i],"(Ljava/lang/String;)V",&value,1,&r))return false;
        break;
      }
  (dvm_set_field)(vm,response,"entity","Lorg/apache/http/HttpEntity;",(union dvm_value) {
    .l=basic
  });
  if(!am_vcall(vm,request,"isAborted","()Z",NULL,0,&aborted))return false;
  if(aborted.i || http_client_flag(vm,self,"shutdown")) {
    conn_disconnect(vm,connection,NULL,0,&r);
    dvm__throw(vm,"java/io/InterruptedIOException","Request aborted");
    return false;
  }
  (dvm_set_field)(vm,self,"connection","Ljava/net/HttpURLConnection;",(union dvm_value) {
    .l=connection
  });
  if(object_is_a(vm,request,"org/apache/http/client/methods/HttpRequestBase")) {
    (dvm_set_field)(vm,request,"activeClient","Lorg/apache/http/impl/client/AbstractHttpClient;",(union dvm_value) {
      .l=self
    });
    (dvm_set_field)(vm,request,"activeConnection","Ljava/net/HttpURLConnection;",(union dvm_value) {
      .l=connection
    });
  }
  if(c->resp.content_length==0 && !http_client_release(vm,self,connection))return false;
  RETL(response);
}
static bool http_client_execute(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  if(http_client_flag(vm,self,"executing")) {
    dvm__throw(vm,"java/lang/IllegalStateException","HTTP request already executing");
    return false;
  }
  (dvm_set_field)(vm,self,"executing","Z",(union dvm_value) {
    .i=1
  });
  bool good=http_client_execute_impl(vm,self,args,nargs,out);
  (dvm_set_field)(vm,self,"executing","Z",(union dvm_value) {
    0
  });
  return good;
}
static const struct rt_method rt_http_client[]= {
  M("<init>","()V",http_client_init),M("<init>","(Lorg/apache/http/params/HttpParams;)V",http_client_init),M("<init>","(Lorg/apache/http/conn/ClientConnectionManager;Lorg/apache/http/params/HttpParams;)V",http_client_init),
  M("getParams","()Lorg/apache/http/params/HttpParams;",http_client_params),M("getConnectionManager","()Lorg/apache/http/conn/ClientConnectionManager;",http_client_manager),
  M("execute","(Lorg/apache/http/client/methods/HttpUriRequest;)Lorg/apache/http/HttpResponse;",http_client_execute),M("execute","(Lorg/apache/http/client/methods/HttpUriRequest;Lorg/apache/http/protocol/HttpContext;)Lorg/apache/http/HttpResponse;",http_client_execute),
  M("getCookieStore","()Lorg/apache/http/client/CookieStore;",http_client_unsupported),M("getCredentialsProvider","()Lorg/apache/http/client/CredentialsProvider;",http_client_unsupported),M_END
};
static const struct rt_method rt_http_manager[]= {M("shutdown","()V",http_client_shutdown),M_END};
static const struct rt_method rt_http_managed_stream[]= {M("read","()I",http_client_stream_read),M("read","([B)I",http_client_stream_read),M("read","([BII)I",http_client_stream_read),M("available","()I",http_client_stream_read),M("skip","(J)J",http_client_stream_read),M("close","()V",http_client_stream_close),M_END};

/* org.apache.http.params.HttpProtocolParams, client.params.HttpClientParams and conn.params
 * beans: typed accessors over the HttpParams key/value store, with the library's defaults. */
static bool http_param_key(struct dvm *vm,const char *method,const char **key,char *kind,union dvm_value *dflt)
{
  static const struct {
    const char *name,*key;
    char kind; /* Z boolean, I int, L object */
    int dflt;
  } map[]= {
    {"HttpElementCharset","http.protocol.element-charset",'L',0},{"ContentCharset","http.protocol.content-charset",'L',0},
    {"Version","http.protocol.version",'L',0},{"UserAgent","http.useragent",'L',0},
    {"UseExpectContinue","http.protocol.expect-continue",'Z',0},{"ExpectContinue","http.protocol.expect-continue",'Z',0},
    {"Redirecting","http.protocol.handle-redirects",'Z',1},{"Authenticating","http.protocol.handle-authentication",'Z',1},
    {"CookiePolicy","http.protocol.cookie-policy",'L',0}
  };
  const bool setter=!strncmp(method,"set",3);
  const char *name=method+(setter ? 3 : !strncmp(method,"get",3) ? 3 : !strncmp(method,"is",2) ? 2 : 0);
  for(size_t i=0; i<sizeof map/sizeof map[0]; ++i) {
    if(strcmp(name,map[i].name))continue;
    *key=map[i].key;
    *kind=map[i].kind;
    dflt->i=map[i].dflt;
    if(!strcmp(name,"HttpElementCharset"))dflt->l=dvm_new_string(vm,"US-ASCII");
    else if(!strcmp(name,"ContentCharset"))dflt->l=dvm_new_string(vm,"ISO-8859-1");
    else if(!strcmp(name,"CookiePolicy"))dflt->l=dvm_new_string(vm,"best-match");
    return true;
  }
  dvm__throw(vm,"java/lang/NoSuchMethodError","%s",method);
  return false;
}
static bool http_typed_params(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)self;
  if(!ARG(0).l) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","HTTP parameters may not be null");
    return false;
  }
  const char *method=builtin_name(vm),*key=NULL;
  char kind=0;
  union dvm_value dflt= {0},query[2]= {{0},{0}},r= {0};
  if(!http_param_key(vm,method,&key,&kind,&dflt))return false;
  query[0].l=dvm_new_string(vm,key);
  if(!strncmp(method,"set",3)) {
    query[1]=ARG(1);
    return kind=='Z' ? am_vcall(vm,ARG(0).l,"setBooleanParameter","(Ljava/lang/String;Z)Lorg/apache/http/params/HttpParams;",query,2,&r)
           : am_vcall(vm,ARG(0).l,"setParameter","(Ljava/lang/String;Ljava/lang/Object;)Lorg/apache/http/params/HttpParams;",query,2,&r);
  }
  if(kind=='Z') {
    query[1]=dflt;
    if(!am_vcall(vm,ARG(0).l,"getBooleanParameter","(Ljava/lang/String;Z)Z",query,2,&r))return false;
    *out=r;
    return true;
  }
  if(!am_vcall(vm,ARG(0).l,"getParameter","(Ljava/lang/String;)Ljava/lang/Object;",query,1,&r))return false;
  out->l=r.l ? r.l : dflt.l;
  return true;
}
static const struct rt_method rt_http_protocol_params[]= {
  SM("getHttpElementCharset","(Lorg/apache/http/params/HttpParams;)Ljava/lang/String;",http_typed_params),SM("setHttpElementCharset","(Lorg/apache/http/params/HttpParams;Ljava/lang/String;)V",http_typed_params),
  SM("getContentCharset","(Lorg/apache/http/params/HttpParams;)Ljava/lang/String;",http_typed_params),SM("setContentCharset","(Lorg/apache/http/params/HttpParams;Ljava/lang/String;)V",http_typed_params),
  SM("getVersion","(Lorg/apache/http/params/HttpParams;)Lorg/apache/http/ProtocolVersion;",http_typed_params),SM("setVersion","(Lorg/apache/http/params/HttpParams;Lorg/apache/http/ProtocolVersion;)V",http_typed_params),
  SM("getUserAgent","(Lorg/apache/http/params/HttpParams;)Ljava/lang/String;",http_typed_params),SM("setUserAgent","(Lorg/apache/http/params/HttpParams;Ljava/lang/String;)V",http_typed_params),
  SM("useExpectContinue","(Lorg/apache/http/params/HttpParams;)Z",http_typed_params),SM("setUseExpectContinue","(Lorg/apache/http/params/HttpParams;Z)V",http_typed_params),M_END
};
static const struct rt_method rt_http_client_params[]= {
  SM("isRedirecting","(Lorg/apache/http/params/HttpParams;)Z",http_typed_params),SM("setRedirecting","(Lorg/apache/http/params/HttpParams;Z)V",http_typed_params),
  SM("isAuthenticating","(Lorg/apache/http/params/HttpParams;)Z",http_typed_params),SM("setAuthenticating","(Lorg/apache/http/params/HttpParams;Z)V",http_typed_params),
  SM("getCookiePolicy","(Lorg/apache/http/params/HttpParams;)Ljava/lang/String;",http_typed_params),SM("setCookiePolicy","(Lorg/apache/http/params/HttpParams;Ljava/lang/String;)V",http_typed_params),M_END
};

/* conn.params beans: ConnPerRouteBean holds the per-route limit, ConnManagerParamBean writes the
 * connection-manager keys into the HttpParams it wraps. */
static const struct rt_field rt_http_conn_per_route_fields[]= {{"max","I"},F_END};
static const struct rt_field rt_http_conn_bean_fields[]= {{"params","Lorg/apache/http/params/HttpParams;"},F_END};
static bool http_conn_per_route(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  const char *name=builtin_name(vm);
  union dvm_value max= {0};
  if(!strcmp(name,"<init>")) {
    (dvm_set_field)(vm,self,"max","I",nargs ? ARG(0) : (union dvm_value) {
      .i=2
    });
    RETV();
  }
  (dvm_get_field)(vm,self,"max","I",&max);
  if(!strcmp(name,"setDefaultMaxPerRoute")) {
    if(ARG(0).i<1) {
      dvm__throw(vm,"java/lang/IllegalArgumentException","The maximum must be greater than 0.");
      return false;
    }
    (dvm_set_field)(vm,self,"max","I",ARG(0));
    RETV();
  }
  RETI(max.i);
}
static bool http_conn_manager_bean(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  (void)out;
  const char *name=builtin_name(vm);
  if(!strcmp(name,"<init>")) {
    (dvm_set_field)(vm,self,"params","Lorg/apache/http/params/HttpParams;",ARG(0));
    RETV();
  }
  dvm_ref params=http_params_field(vm,self,"params","Lorg/apache/http/params/HttpParams;");
  union dvm_value query[2]= {{0},ARG(0)},r= {0};
  if(!strcmp(name,"setTimeout")) {
    query[0].l=dvm_new_string(vm,"http.conn-manager.timeout");
    return am_vcall(vm,params,"setLongParameter","(Ljava/lang/String;J)Lorg/apache/http/params/HttpParams;",query,2,&r);
  }
  if(!strcmp(name,"setMaxTotalConnections")) {
    query[0].l=dvm_new_string(vm,"http.conn-manager.max-total");
    return am_vcall(vm,params,"setIntParameter","(Ljava/lang/String;I)Lorg/apache/http/params/HttpParams;",query,2,&r);
  }
  query[0].l=dvm_new_string(vm,"http.conn-manager.max-per-route");
  return am_vcall(vm,params,"setParameter","(Ljava/lang/String;Ljava/lang/Object;)Lorg/apache/http/params/HttpParams;",query,2,&r);
}
static const struct rt_method rt_http_conn_per_route[]= {
  M("<init>","(I)V",http_conn_per_route),M("<init>","()V",http_conn_per_route),M("getDefaultMax","()I",http_conn_per_route),
  M("setDefaultMaxPerRoute","(I)V",http_conn_per_route),M("getMaxForRoute","(Lorg/apache/http/conn/routing/HttpRoute;)I",http_conn_per_route),M_END
};
static const struct rt_method rt_http_conn_manager_bean[]= {
  M("<init>","(Lorg/apache/http/params/HttpParams;)V",http_conn_manager_bean),M("setTimeout","(J)V",http_conn_manager_bean),
  M("setMaxTotalConnections","(I)V",http_conn_manager_bean),M("setConnectionsPerRoute","(Lorg/apache/http/conn/params/ConnPerRouteBean;)V",http_conn_manager_bean),M_END
};

/* conn.scheme.Scheme / SchemeRegistry and the thread-safe manager that carries them. */
static const struct rt_field rt_http_scheme_fields[]= {
  {"name","Ljava/lang/String;"},{"factory","Ljava/lang/Object;"},{"port","I"},F_END
};
static bool http_scheme(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  const char *name=builtin_name(vm);
  union dvm_value v= {0};
  if(!strcmp(name,"<init>")) {
    if(!ARG(0).l || !ARG(1).l) {
      dvm__throw(vm,"java/lang/IllegalArgumentException","%s may not be null",ARG(0).l ? "Socket factory" : "Scheme name");
      return false;
    }
    if(ARG(2).i<=0 || ARG(2).i>0xffff) {
      dvm__throw(vm,"java/lang/IllegalArgumentException","Port is invalid: %d",ARG(2).i);
      return false;
    }
    union dvm_value lower= {0};
    if(!am_vcall(vm,ARG(0).l,"toLowerCase","()Ljava/lang/String;",NULL,0,&lower))return false;
    (dvm_set_field)(vm,self,"name","Ljava/lang/String;",lower);
    (dvm_set_field)(vm,self,"factory","Ljava/lang/Object;",ARG(1));
    (dvm_set_field)(vm,self,"port","I",ARG(2));
    RETV();
  }
  if(!strcmp(name,"getName")) {
    (dvm_get_field)(vm,self,"name","Ljava/lang/String;",&v);
    RETL(v.l);
  }
  if(!strcmp(name,"getSocketFactory")) {
    (dvm_get_field)(vm,self,"factory","Ljava/lang/Object;",&v);
    RETL(v.l);
  }
  (dvm_get_field)(vm,self,"port","I",&v);
  if(!strcmp(name,"resolvePort"))RETI(ARG(0).i>0 ? ARG(0).i : v.i);
  if(!strcmp(name,"isLayered")) {
    union dvm_value f= {0};
    (dvm_get_field)(vm,self,"factory","Ljava/lang/Object;",&f);
    RETI(f.l && object_is_a(vm,f.l,"Lorg/apache/http/conn/scheme/LayeredSocketFactory;"));
  }
  RETI(v.i);
}
static const struct rt_method rt_http_scheme[]= {
  M("<init>","(Ljava/lang/String;Lorg/apache/http/conn/scheme/SocketFactory;I)V",http_scheme),M("getName","()Ljava/lang/String;",http_scheme),
  M("getSocketFactory","()Lorg/apache/http/conn/scheme/SocketFactory;",http_scheme),M("getDefaultPort","()I",http_scheme),
  M("resolvePort","(I)I",http_scheme),M("isLayered","()Z",http_scheme),M_END
};
static const struct rt_field rt_http_scheme_registry_fields[]= {{"schemes","Ljava/util/ArrayList;"},F_END};
static bool http_scheme_registry(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  const char *name=builtin_name(vm);
  dvm_ref list=http_params_field(vm,self,"schemes","Ljava/util/ArrayList;");
  if(!list) {
    list=coll_new_list(vm,"Ljava/util/ArrayList;");
    if(!list)return false;
    (dvm_set_field)(vm,self,"schemes","Ljava/util/ArrayList;",(union dvm_value) {
      .l=list
    });
  }
  if(!strcmp(name,"<init>"))RETV();
  if(!strcmp(name,"getSchemeNames")) {
    dvm_ref names=coll_new_list(vm,"Ljava/util/ArrayList;");
    struct rt_list *schemes=list_of(vm,list);
    for(int i=0; names && schemes && i<(int)schemes->size; ++i) {
      union dvm_value n= {0},ignored= {0};
      if(!am_vcall(vm,schemes->items[i],"getName","()Ljava/lang/String;",NULL,0,&n) || !list_add(vm,names,&n,1,&ignored))return false;
      schemes=list_of(vm,list);
    }
    RETL(names);
  }
  /* register / unregister / get / getScheme: look the scheme up by name, then act. */
  const bool registering=!strcmp(name,"register");
  if(!ARG(0).l) {
    dvm__throw(vm,"java/lang/IllegalArgumentException","%s may not be null",registering ? "Scheme" : "Name");
    return false;
  }
  union dvm_value key= {0};
  if(registering) {
    if(!am_vcall(vm,ARG(0).l,"getName","()Ljava/lang/String;",NULL,0,&key))return false;
  } else if(!am_vcall(vm,ARG(0).l,"toLowerCase","()Ljava/lang/String;",NULL,0,&key))return false;
  struct rt_list *schemes=list_of(vm,list);
  int found=-1;
  for(int i=0; schemes && i<(int)schemes->size; ++i) {
    union dvm_value n= {0},eq= {0};
    if(!am_vcall(vm,schemes->items[i],"getName","()Ljava/lang/String;",NULL,0,&n) ||
       !am_vcall(vm,n.l,"equals","(Ljava/lang/Object;)Z",&key,1,&eq))return false;
    schemes=list_of(vm,list);
    if(eq.i) {
      found=i;
      break;
    }
  }
  union dvm_value previous= {.l=found>=0 ? schemes->items[found] : 0},r= {0},index= {.i=found};
  if(registering) {
    if(found>=0 && !am_vcall(vm,list,"remove","(I)Ljava/lang/Object;",&index,1,&r))return false;
    if(!am_vcall(vm,list,"add","(Ljava/lang/Object;)Z",args,1,&r))return false;
    RETL(previous.l);
  }
  if(!strcmp(name,"getScheme") && found<0) {
    dvm__throw(vm,"java/lang/IllegalStateException","Scheme '%s' not registered.",dvm_string_utf8(vm,ARG(0).l));
    return false;
  }
  if(!strcmp(name,"unregister") && found>=0 && !am_vcall(vm,list,"remove","(I)Ljava/lang/Object;",&index,1,&r))return false;
  RETL(previous.l);
}
static const struct rt_method rt_http_scheme_registry[]= {
  M("<init>","()V",http_scheme_registry),M("register","(Lorg/apache/http/conn/scheme/Scheme;)Lorg/apache/http/conn/scheme/Scheme;",http_scheme_registry),
  M("unregister","(Ljava/lang/String;)Lorg/apache/http/conn/scheme/Scheme;",http_scheme_registry),M("get","(Ljava/lang/String;)Lorg/apache/http/conn/scheme/Scheme;",http_scheme_registry),
  M("getScheme","(Ljava/lang/String;)Lorg/apache/http/conn/scheme/Scheme;",http_scheme_registry),M("getSchemeNames","()Ljava/util/List;",http_scheme_registry),M_END
};
static const struct rt_field rt_http_tsccm_fields[]= {
  {"client","Lorg/apache/http/impl/client/AbstractHttpClient;"},{"params","Lorg/apache/http/params/HttpParams;"},
  {"registry","Lorg/apache/http/conn/scheme/SchemeRegistry;"},F_END
};
static bool http_tsccm(struct dvm *vm,dvm_ref self,const union dvm_value *args,int nargs,union dvm_value *out)
{
  const char *name=builtin_name(vm);
  if(!strcmp(name,"<init>")) {
    if(!ARG(0).l || !ARG(1).l) {
      dvm__throw(vm,"java/lang/IllegalArgumentException","%s may not be null",ARG(0).l ? "Scheme registry" : "HTTP parameters");
      return false;
    }
    (dvm_set_field)(vm,self,"params","Lorg/apache/http/params/HttpParams;",ARG(0));
    (dvm_set_field)(vm,self,"registry","Lorg/apache/http/conn/scheme/SchemeRegistry;",ARG(1));
    RETV();
  }
  if(!strcmp(name,"getSchemeRegistry"))RETL(http_params_field(vm,self,"registry","Lorg/apache/http/conn/scheme/SchemeRegistry;"));
  if(!strcmp(name,"shutdown"))return http_client_shutdown(vm,self,args,nargs,out);
  RETV(); /* closeIdleConnections / closeExpiredConnections: no pooled connections exist */
}
static const struct rt_method rt_http_tsccm[]= {
  M("<init>","(Lorg/apache/http/params/HttpParams;Lorg/apache/http/conn/scheme/SchemeRegistry;)V",http_tsccm),
  M("getSchemeRegistry","()Lorg/apache/http/conn/scheme/SchemeRegistry;",http_tsccm),M("shutdown","()V",http_tsccm),
  M("closeIdleConnections","(JLjava/util/concurrent/TimeUnit;)V",http_tsccm),M("closeExpiredConnections","()V",http_tsccm),M_END
};
