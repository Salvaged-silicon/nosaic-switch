/* sendraw IFACE COUNT HEX... : send a raw Ethernet frame COUNT times */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <linux/if_packet.h>
#include <net/if.h>
int main(int c, char **v){
  unsigned char f[2000]; int n=0;
  for(int i=3;i<c;i++){ char *p=v[i]; while(p[0]&&p[1]){ unsigned x; sscanf(p,"%2x",&x); f[n++]=x; p+=2; } }
  int s=socket(AF_PACKET,SOCK_RAW,0); struct sockaddr_ll a={0};
  a.sll_family=AF_PACKET; a.sll_ifindex=if_nametoindex(v[1]); a.sll_halen=6; memcpy(a.sll_addr,f,6);
  for(int k=0;k<atoi(v[2]);k++){ if(sendto(s,f,n,0,(void*)&a,sizeof a)<0) perror("sendto"); usleep(200000);} 
  printf("sent %d x %d bytes\n",atoi(v[2]),n); return 0; }
