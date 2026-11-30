#pragma once

#include <cstddef>
#include <iostream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <string_view>

namespace omega::play {

// Checkpoint 132pw3 (port-only, up to 3 CPU partners): while partner 2's or 3's driver state is swapped in, its log
// lines read "Coop partner 2 ..." / "Coop partner 3 ..." (the first "Coop partner" of each line is tagged).
class CoopLogTag:public std::streambuf{
public:
    CoopLogTag()=default;
    CoopLogTag(const CoopLogTag&)=delete;
    CoopLogTag& operator=(const CoopLogTag&)=delete;
    ~CoopLogTag() override{end();}
    void begin(std::size_t partner){
        if(previous_)throw std::logic_error("Coop partner log tag: already tagging");
        tag_="Coop partner "+std::to_string(partner);
        previous_=std::cout.rdbuf(this);
    }
    void end(){
        if(!previous_)return;
        flush_line();
        std::cout.rdbuf(previous_);
        previous_=nullptr;
    }
protected:
    int_type overflow(int_type c) override{
        if(traits_type::eq_int_type(c,traits_type::eof()))return traits_type::not_eof(c);
        line_.push_back(traits_type::to_char_type(c));
        if(line_.back()=='\n')flush_line();
        return c;
    }
    std::streamsize xsputn(const char* s,std::streamsize n) override{
        for(std::streamsize i=0;i<n;++i)overflow(traits_type::to_int_type(s[i]));
        return n;
    }
    int sync() override{return previous_?previous_->pubsync():0;}
private:
    void flush_line(){
        if(line_.empty()||!previous_)return;
        constexpr std::string_view untagged="Coop partner";
        if(const auto at=line_.find(untagged);at!=std::string::npos
           &&(at+untagged.size()==line_.size()||line_[at+untagged.size()]==' '||line_[at+untagged.size()]==':'))
            line_.replace(at,untagged.size(),tag_);
        previous_->sputn(line_.data(),static_cast<std::streamsize>(line_.size()));
        line_.clear();
    }
    std::streambuf* previous_{};
    std::string tag_,line_;
};

} // namespace omega::play
