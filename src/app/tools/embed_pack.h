#ifndef SKI_EMBED_PACK_H
#define SKI_EMBED_PACK_H

#include <string>
#include <vector>

int run_embed_pack(const std::vector<std::string> &args,
                   const std::string &program);

int run_embed_append(const std::vector<std::string> &args,
                     const std::string &program);

#endif
