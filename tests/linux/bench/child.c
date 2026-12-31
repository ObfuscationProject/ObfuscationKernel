// Both links must reach main with the argument supplied by the parent.
int main(int argc, char** argv)
{
    return argc == 2 && argv[1][0] == '-' ? 0 : 1;
}
